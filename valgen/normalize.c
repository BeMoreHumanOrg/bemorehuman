// SPDX-FileCopyrightText: 2022 Brian Calhoun <brian@bemorehuman.org>
//
// SPDX-License-Identifier: MIT
//
// MIT License
//
// Permission is hereby granted, free of charge, to any person obtaining a copy of
// this software and associated documentation files (the "Software"), to deal in
// the Software without restriction, including without limitation the rights to
// use, copy, modify, merge, publish, distribute, sublicense, and/or sell copies
// of the Software, and to permit persons to whom the Software is furnished to do
// so, subject to the following conditions:
//
// The above copyright notice and this permission notice shall be included in all
// copies or substantial portions of the Software.
//
// THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
// IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY, FITNESS
// FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR
// COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER
// IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN
// CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.

// This file is part of bemorehuman. See https://bemorehuman.org

//
// normalize: the C replacement for normalize.sh.
//
// Takes a MovieLens-style ratings file and normalizes element ids to dense
// sequential bmhids (1..N, ranked by ascending original element id), and
// regenerates the id-map and elements files the rest of the pipeline uses.
//
// Inputs:
//   ratings file: lines of "userid,eltid,rating" — comma- or tab-separated,
//                 fields must be pure non-negative integers. Blank lines are
//                 skipped; anything else malformed is a hard error (with the
//                 line number), because silently passing bad data through to
//                 valgen is worse than stopping.
//   product file (optional, default product.csv): lines of "movieid,rest..."
//                 (product.csv). Only used for elements.out.
//
// Outputs (written next to the ratings file):
//   ratings output:    "userid,bmhid,rating" — sorted by (userid, bmhid)
//                      unless --no-sort. Default target: replaces the ratings
//                      file (see --output).
//   bmhid-otherid.out: "bmhid,original_eltid" per line.
//   elements.out:      the product file with the first column replaced by the
//                      bmhid, keeping only products that appear in the ratings
//                      file. Skipped (with a warning) if the product file is
//                      missing — an existing elements.out is left alone.
//
// Why C and not a shell script:
//   - The old script did three full sorts of the ratings file (unique-elt
//     extraction, the join's sort, and the final cosmetic sort) plus a
//     25M x 59K join. This does at most one sort — the final cosmetic one —
//     via an in-memory LSD radix sort, and --no-sort skips it entirely. The
//     elt->bmhid remap is a hash lookup, so no join at all.
//   - No dependency on sort/join/awk/cut behavior, which varies across
//     platforms (the old script's join assumed inputs sorted in join's
//     comparison order, which numeric sort -g does not guarantee on every
//     system). This runs anywhere there's a C compiler.
//   - Safety: every output is written to a temp file and renamed into place
//     only after all outputs validate, so a failure mid-run can never leave a
//     truncated or corrupt ratings file. (The old script modified ratings.out
//     in place with no error checking at all.)
//
// Idempotent: running on an already-normalized file yields the identity
// mapping and byte-identical outputs.
//

#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <inttypes.h>
#include <getopt.h>
#include <unistd.h>   // getpid(), for unique temp-file names

#define PROGRESS_INTERVAL 1000000ULL
#define OUT_BUF_SIZE (1 << 20)

//
// elt -> bmhid mapping. Open-addressing hash with linear probing. Entries
// carry the bmhid so pass 2 and the elements remap are both O(1) lookups.
//
typedef struct {
    uint64_t elt;
    uint32_t bmhid;   // valid only when used
    bool used;
} elt_entry_t;

typedef struct {
    elt_entry_t *entries;
    size_t cap;       // power of two
    size_t count;
} elt_hash_t;

static void *xmalloc(size_t n)
{
    void *p = malloc(n);
    if (p == NULL)
    {
        fprintf(stderr, "Out of memory allocating %zu bytes. Exiting.\n", n);
        exit(1);
    }
    return p;
}

static void die(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fprintf(stderr, "\n");
    exit(1);
}

// Fibonacci-style hashing: good distribution even for small sequential ids.
static inline size_t hash_idx(uint64_t x, size_t cap)
{
    x ^= x >> 33;
    x *= 0xff51afd7ed558ccdULL;
    x ^= x >> 33;
    return (size_t) (x & (cap - 1));
}

static void hash_init(elt_hash_t *h, size_t cap)
{
    h->cap = cap;
    h->count = 0;
    h->entries = xmalloc(cap * sizeof(elt_entry_t));
    memset(h->entries, 0, cap * sizeof(elt_entry_t));   // used = false
}

static void hash_grow(elt_hash_t *h)
{
    size_t new_cap = h->cap * 2;
    elt_entry_t *old = h->entries;
    size_t old_cap = h->cap;

    h->entries = xmalloc(new_cap * sizeof(elt_entry_t));
    memset(h->entries, 0, new_cap * sizeof(elt_entry_t));
    h->cap = new_cap;
    h->count = 0;

    for (size_t i = 0; i < old_cap; i++)
    {
        if (!old[i].used)
            continue;
        size_t j = hash_idx(old[i].elt, new_cap);
        while (h->entries[j].used)
            j = (j + 1) & (new_cap - 1);
        h->entries[j] = old[i];
        h->count++;
    }
    free(old);
}

// Find elt's entry, inserting it if missing. Grows before probing (never
// during), so the returned pointer stays valid. *added (if given) reports
// whether the entry was newly created.
static elt_entry_t *hash_find_or_add(elt_hash_t *h, uint64_t elt, bool *added)
{
    if ((h->count + 1) * 10 >= h->cap * 7)
        hash_grow(h);

    size_t i = hash_idx(elt, h->cap);
    while (h->entries[i].used)
    {
        if (h->entries[i].elt == elt)
        {
            if (added != NULL)
                *added = false;
            return &h->entries[i];
        }
        i = (i + 1) & (h->cap - 1);
    }

    h->entries[i].elt = elt;
    h->entries[i].bmhid = 0;
    h->entries[i].used = true;
    h->count++;
    if (added != NULL)
        *added = true;
    return &h->entries[i];
}

static elt_entry_t *hash_find(elt_hash_t *h, uint64_t elt)
{
    size_t i = hash_idx(elt, h->cap);
    while (h->entries[i].used)
    {
        if (h->entries[i].elt == elt)
            return &h->entries[i];
        i = (i + 1) & (h->cap - 1);
    }
    return NULL;
}

//
// Parsing helpers. Fields must be pure non-negative integers (no surrounding
// whitespace); anything else is malformed. The ratings line separator is a
// tab if the line contains one, else a comma — matching the old script's
// cut-based handling of both comma- and tab-separated input.
//
static bool parse_uint_field(const char *start, const char *end, uint64_t *out)
{
    if (start == end)
        return false;

    uint64_t v = 0;
    for (const char *p = start; p < end; p++)
    {
        if (*p < '0' || *p > '9')
            return false;
        // Overflow guard.
        if (v > (UINT64_MAX - 9) / 10)
            return false;
        v = v * 10 + (uint64_t) (*p - '0');
    }
    *out = v;
    return true;
}

// Strip trailing \n / \r\n in place; returns the new length.
static size_t strip_eol(char *line, size_t len)
{
    while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r'))
        len--;
    return len;
}

// Parse a "userid,eltid,rating" line (sep = '\t' or ','). Fields 1-3 must be
// present and pure integers; extra fields beyond 3 are a malformed-line error
// (valgen's own parser rejects those too, so failing here is consistent and
// earlier). Returns false on malformed; *why (if given) points at a static
// description of the problem.
static bool parse_rating_line(char *line, size_t len,
                              uint32_t *userid, uint64_t *eltid, uint32_t *rating,
                              const char **why)
{
    char sep = (memchr(line, '\t', len) != NULL) ? '\t' : ',';

    char *f1_end = memchr(line, sep, len);
    if (f1_end == NULL)
    {
        if (why != NULL) *why = "fewer than 3 fields";
        return false;
    }

    char *f2_start = f1_end + 1;
    char *f2_end = memchr(f2_start, sep, len - (size_t) (f2_start - line));
    if (f2_end == NULL)
    {
        if (why != NULL) *why = "fewer than 3 fields";
        return false;
    }

    uint64_t v;
    // Field 3 runs to end of line: any further separator makes it malformed.
    if (!parse_uint_field(line, f1_end, &v))
    {
        if (why != NULL) *why = "userid is not a pure integer";
        return false;
    }
    if (v > UINT32_MAX)
    {
        if (why != NULL) *why = "userid exceeds 32 bits";
        return false;
    }
    *userid = (uint32_t) v;

    if (!parse_uint_field(f2_start, f2_end, eltid))
    {
        if (why != NULL) *why = "eltid is not a pure integer";
        return false;
    }

    if (!parse_uint_field(f2_end + 1, line + len, &v))
    {
        if (why != NULL) *why = "rating is not a pure integer (trailing junk or extra fields?)";
        return false;
    }
    if (v > 255)
    {
        if (why != NULL) *why = "rating exceeds 255";
        return false;
    }
    *rating = (uint32_t) v;

    return true;
}

//
// LSD radix sort of the record arrays: 16-bit digit passes over the 64-bit
// keys, where key = (userid << 32) | bmhid, so the final order is
// (userid, bmhid) ascending. Passes whose digit is zero for every key are
// skipped (bmhid/userid fitting in 16 bits) — LSD radix stays correct without
// constant digits. The rating payload travels in a parallel array.
//
// Stable: records with equal keys keep their input order. With an even pass
// count the result lands back in the original buffers; an odd count is copied
// back for the caller.
//
static void radix_sort_records(uint64_t *keys, uint8_t *ratings, size_t n,
                               uint32_t max_userid, uint32_t max_bmhid)
{
    const bool run_pass[4] = {
        true,                        // pass 0: bmhid bits 0-15 (key low half)
        max_bmhid >= (1u << 16),    // pass 1: bmhid bits 16-31
        true,                        // pass 2: userid bits 0-15 (key high half)
        max_userid >= (1u << 16)    // pass 3: userid bits 16-31
    };

    uint32_t *count = (uint32_t *) xmalloc(65536 * sizeof(uint32_t));
    uint64_t *keys_dst = (uint64_t *) xmalloc(n * sizeof(uint64_t));
    uint8_t *rat_dst = (uint8_t *) xmalloc(n);

    uint64_t *keys_src = keys;
    uint8_t *rat_src = ratings;
    uint32_t passes_run = 0;

    for (int pass = 0; pass < 4; pass++)
    {
        if (!run_pass[pass])
            continue;

        const uint32_t shift = (uint32_t) pass * 16;

        memset(count, 0, 65536 * sizeof(uint32_t));
        for (size_t i = 0; i < n; i++)
            count[(keys_src[i] >> shift) & 0xFFFF]++;

        uint32_t sum = 0;
        for (int b = 0; b < 65536; b++)
        {
            const uint32_t c = count[b];
            count[b] = sum;
            sum += c;
        }

        for (size_t i = 0; i < n; i++)
        {
            const size_t pos = count[(keys_src[i] >> shift) & 0xFFFF]++;
            keys_dst[pos] = keys_src[i];
            rat_dst[pos] = rat_src[i];
        }

        uint64_t *tk = keys_src; keys_src = keys_dst; keys_dst = tk;
        uint8_t *tr = rat_src; rat_src = rat_dst; rat_dst = tr;
        passes_run++;
    }

    // Odd pass count: the sorted data is in the scratch buffers — copy back.
    if (passes_run & 1)
    {
        memcpy(keys, keys_src, n * sizeof(uint64_t));
        memcpy(ratings, rat_src, n);
    }

    free(count);
    // Free the scratch buffers. The per-pass swaps can leave them in either
    // pointer pair, so identify them by comparing against the caller's
    // originals — freeing keys_dst/rat_dst unconditionally would free the
    // caller's arrays whenever an odd number of passes ran.
    free((keys_src != keys) ? keys_src : keys_dst);
    free((rat_src != ratings) ? rat_src : rat_dst);
}

static int u64_cmp(const void *a, const void *b)
{
    uint64_t x = *(const uint64_t *) a;
    uint64_t y = *(const uint64_t *) b;
    return (x > y) - (x < y);
}

//
// Temp-file bookkeeping: outputs go to "<target>.normalize-tmp.<pid>" and
// are renamed into place only once every output has validated. On any
// failure the temps are removed and the originals are untouched.
//
typedef struct {
    char temp_path[4096];
    const char *target;
    FILE *fp;
} temp_output_t;

#define MAX_TEMP_OUTPUTS 3

static temp_output_t g_temps[MAX_TEMP_OUTPUTS];
static int g_num_temps = 0;

static void cleanup_temps(void)
{
    for (int i = 0; i < g_num_temps; i++)
    {
        if (g_temps[i].fp != NULL)
            fclose(g_temps[i].fp);
        remove(g_temps[i].temp_path);
    }
    g_num_temps = 0;
}

static FILE *open_temp(const char *target)
{
    if (g_num_temps >= MAX_TEMP_OUTPUTS)
        die("Internal error: too many temp outputs.");

    temp_output_t *t = &g_temps[g_num_temps];
    t->target = target;
    snprintf(t->temp_path, sizeof(t->temp_path), "%s.normalize-tmp.%d",
             target, (int) getpid());

    t->fp = fopen(t->temp_path, "w");
    if (t->fp == NULL)
    {
        fprintf(stderr, "Cannot open temp output file %s. Exiting.\n", t->temp_path);
        cleanup_temps();
        exit(1);
    }
    g_num_temps++;
    return t->fp;
}

// Rename every temp output into place. Called only after all outputs are
// written and validated.
static void rename_temps(void)
{
    for (int i = 0; i < g_num_temps; i++)
    {
        if (fclose(g_temps[i].fp) != 0)
        {
            fprintf(stderr, "Error closing %s.\n", g_temps[i].temp_path);
            cleanup_temps();
            exit(1);
        }
        g_temps[i].fp = NULL;
    }
    for (int i = 0; i < g_num_temps; i++)
    {
        if (rename(g_temps[i].temp_path, g_temps[i].target) != 0)
        {
            fprintf(stderr, "Error renaming %s to %s. Exiting (originals untouched).\n",
                    g_temps[i].temp_path, g_temps[i].target);
            cleanup_temps();
            exit(1);
        }
    }
    g_num_temps = 0;
}

// Directory prefix of a path, including the trailing '/': "a/b/c" -> "a/b/",
// "c" -> "".
static void dir_prefix(const char *path, char *out, size_t out_len)
{
    const char *slash = strrchr(path, '/');
    if (slash == NULL)
    {
        out[0] = '\0';
        return;
    }
    size_t n = (size_t) (slash - path) + 1;
    if (n >= out_len)
        n = out_len - 1;
    memcpy(out, path, n);
    out[n] = '\0';
}

static void usage(const char *prog)
{
    printf("Usage: %s [options] [ratings_file [product_file]]\n", prog);
    printf("\n");
    printf("Normalizes element ids in a ratings file to dense sequential\n");
    printf("bmhids (1..N by ascending original elt id), and writes\n");
    printf("bmhid-otherid.out and elements.out next to the ratings file.\n");
    printf("\n");
    printf("  ratings_file    default: ratings.out (\"userid,eltid,rating\" lines,\n");
    printf("                  comma- or tab-separated)\n");
    printf("  product_file    default: product.csv (\"movieid,rest...\" lines;\n");
    printf("                  used for elements.out; missing file is skipped)\n");
    printf("\n");
    printf("  -o, --output FILE  write the normalized ratings to FILE instead of\n");
    printf("                     replacing ratings_file (use this to keep the raw\n");
    printf("                     input around)\n");
    printf("      --no-sort      skip the final (userid, bmhid) sort of the output\n");
    printf("      --help         this message\n");
    printf("\n");
    printf("Outputs are written to temp files and renamed into place only after\n");
    printf("everything validates, so a failure never corrupts the inputs.\n");
}

int main(int argc, char **argv)
{
    static struct option long_opts[] = {
        {"output",  required_argument, NULL, 'o'},
        {"no-sort", no_argument,       NULL, 1000},
        {"help",    no_argument,       NULL, 1001},
        {NULL, 0, NULL, 0}
    };

    const char *output_path = NULL;   // NULL = replace the ratings file
    bool no_sort = false;
    int opt;

    while ((opt = getopt_long(argc, argv, "o:", long_opts, NULL)) != -1)
    {
        switch (opt)
        {
            case 'o':
                output_path = optarg;
                break;
            case 1000:
                no_sort = true;
                break;
            case 1001:
                usage(argv[0]);
                return 0;
            default:
                usage(argv[0]);
                return 1;
        }
    }

    const char *ratings_file = (optind < argc) ? argv[optind++] : "ratings.out";
    const char *product_file = (optind < argc) ? argv[optind++] : "product.csv";

    if (optind < argc)
    {
        fprintf(stderr, "Too many arguments.\n");
        usage(argv[0]);
        return 1;
    }

    char ratings_dir[4096];
    dir_prefix(ratings_file, ratings_dir, sizeof(ratings_dir));
    char bmhid_map_path[4096], elements_path[4096];
    snprintf(bmhid_map_path, sizeof(bmhid_map_path), "%sbmhid-otherid.out", ratings_dir);
    snprintf(elements_path, sizeof(elements_path), "%selements.out", ratings_dir);

    const char *ratings_out_target = (output_path != NULL) ? output_path : ratings_file;

    printf("*** Starting normalization of %s ***\n", ratings_file);

    //
    // Pass 1: count data lines and collect the unique eltids.
    //
    FILE *fp = fopen(ratings_file, "r");
    if (fp == NULL)
        die("Cannot open ratings file %s. Exiting.", ratings_file);

    elt_hash_t hash;
    hash_init(&hash, 1 << 16);

    uint64_t *uniques = NULL;
    size_t num_uniques = 0, uniques_cap = 0;
    uint64_t num_data_lines = 0, num_blank_lines = 0;

    char *line = NULL;
    size_t line_capacity = 0;
    ssize_t line_length;
    uint64_t lineno = 0;

    while ((line_length = getline(&line, &line_capacity, fp)) != -1)
    {
        lineno++;
        size_t len = strip_eol(line, (size_t) line_length);

        if (len == 0)
        {
            num_blank_lines++;
            continue;
        }

        uint32_t userid, rating;
        uint64_t eltid;
        const char *why;
        if (!parse_rating_line(line, len, &userid, &eltid, &rating, &why))
            die("%s line %" PRIu64 ": malformed: %s. Exiting.", ratings_file, lineno, why);

        bool added;
        hash_find_or_add(&hash, eltid, &added);
        if (added)
        {
            if (num_uniques == uniques_cap)
            {
                uniques_cap = uniques_cap ? uniques_cap * 2 : 4096;
                uniques = (uint64_t *) realloc(uniques, uniques_cap * sizeof(uint64_t));
                if (uniques == NULL)
                    die("Out of memory growing unique-elt list. Exiting.");
            }
            uniques[num_uniques++] = eltid;
        }

        num_data_lines++;
        if (num_data_lines % PROGRESS_INTERVAL == 0)
            printf("pass 1: %" PRIu64 " ratings, %zu unique elts\n", num_data_lines, num_uniques);
    }
    fclose(fp);
    // NOTE: line/line_capacity are reused by the later passes — getline()
    // manages the buffer; freeing it here would leave a dangling pointer.

    if (num_data_lines == 0)
        die("%s contains no ratings. Exiting.", ratings_file);

    printf("pass 1 done: %" PRIu64 " ratings, %zu unique elts, %" PRIu64 " blank lines skipped\n",
           num_data_lines, num_uniques, num_blank_lines);

    //
    // Rank the unique eltids: bmhid = position in ascending order, 1-based.
    //
    qsort(uniques, num_uniques, sizeof(uint64_t), u64_cmp);

    if (num_uniques > UINT32_MAX)
        die("Too many unique eltids (%zu) for 32-bit bmhids. Exiting.", num_uniques);

    for (size_t i = 0; i < num_uniques; i++)
    {
        elt_entry_t *e = hash_find(&hash, uniques[i]);
        if (e == NULL)
            die("Internal error: unique elt %" PRIu64 " missing from hash. Exiting.", uniques[i]);
        e->bmhid = (uint32_t) i + 1;
    }

    //
    // Pass 2: remap every rating to its bmhid, building the record arrays.
    //
    fp = fopen(ratings_file, "r");
    if (fp == NULL)
        die("Cannot re-open ratings file %s. Exiting.", ratings_file);

    uint64_t *keys = (uint64_t *) xmalloc((size_t) num_data_lines * sizeof(uint64_t));
    uint8_t *ratings = (uint8_t *) xmalloc((size_t) num_data_lines);

    uint32_t max_userid = 0, max_bmhid = 0;
    size_t nrecs = 0;
    lineno = 0;

    while ((line_length = getline(&line, &line_capacity, fp)) != -1)
    {
        lineno++;
        size_t len = strip_eol(line, (size_t) line_length);
        if (len == 0)
            continue;

        uint32_t userid, rating;
        uint64_t eltid;
        const char *why;
        if (!parse_rating_line(line, len, &userid, &eltid, &rating, &why))
            die("%s line %" PRIu64 ": malformed: %s. Exiting.", ratings_file, lineno, why);

        if (nrecs == num_data_lines)
            die("%s has more data lines than pass 1 saw — file changed during the run? Exiting.",
                ratings_file);

        elt_entry_t *e = hash_find(&hash, eltid);
        if (e == NULL)
            die("%s line %" PRIu64 ": elt %" PRIu64 " not in the id map — file changed during the run? Exiting.",
                ratings_file, lineno, eltid);

        keys[nrecs] = ((uint64_t) userid << 32) | (uint64_t) e->bmhid;
        ratings[nrecs] = (uint8_t) rating;
        nrecs++;

        if (userid > max_userid) max_userid = userid;
        if ((uint32_t) e->bmhid > max_bmhid) max_bmhid = (uint32_t) e->bmhid;

        if (nrecs % PROGRESS_INTERVAL == 0)
            printf("pass 2: %zu / %" PRIu64 " ratings remapped\n", nrecs, num_data_lines);
    }
    fclose(fp);

    if (nrecs != num_data_lines)
        die("pass 2 saw %zu data lines but pass 1 saw %" PRIu64 " — file changed during the run? Exiting.",
            nrecs, num_data_lines);

    //
    // Final sort (the cosmetic one): (userid, bmhid) ascending.
    //
    if (!no_sort)
    {
        printf("sorting %" PRIu64 " records by (userid, bmhid)...\n", num_data_lines);
        radix_sort_records(keys, ratings, nrecs, max_userid, max_bmhid);
    }
    else
    {
        printf("--no-sort given: skipping the final sort.\n");
    }

    //
    // Write the normalized ratings to its temp file.
    //
    FILE *out_fp = open_temp(ratings_out_target);
    const char *ratings_temp_path = g_temps[g_num_temps - 1].temp_path;
    char *out_buf = (char *) xmalloc(OUT_BUF_SIZE);
    size_t out_pos = 0;
    uint64_t out_lines = 0;

    #define APPEND_U64(v) \
        do { \
            uint64_t _v = (uint64_t) (v); \
            char _d[24]; \
            int _n = 0; \
            if (_v == 0) _d[_n++] = '0'; \
            while (_v != 0) { _d[_n++] = (char) ('0' + (_v % 10)); _v /= 10; } \
            while (_n != 0) out_buf[out_pos++] = _d[--_n]; \
        } while (0)

    for (size_t i = 0; i < nrecs; i++)
    {
        if (out_pos > OUT_BUF_SIZE - 48)
        {
            if (fwrite(out_buf, 1, out_pos, out_fp) != out_pos)
                die("Error writing %s. Exiting.", ratings_temp_path);
            out_pos = 0;
        }
        APPEND_U64(keys[i] >> 32);
        out_buf[out_pos++] = ',';
        APPEND_U64(keys[i] & 0xFFFFFFFFULL);
        out_buf[out_pos++] = ',';
        APPEND_U64(ratings[i]);
        out_buf[out_pos++] = '\n';
        out_lines++;

        if (out_lines % PROGRESS_INTERVAL == 0)
            printf("writing: %" PRIu64 " / %" PRIu64 " ratings\n", out_lines, num_data_lines);
    }
    if (out_pos > 0)
    {
        if (fwrite(out_buf, 1, out_pos, out_fp) != out_pos)
            die("Error writing %s. Exiting.", ratings_temp_path);
    }
    free(out_buf);

    if (out_lines != num_data_lines)
        die("Wrote %" PRIu64 " lines but expected %" PRIu64 ". Exiting.", out_lines, num_data_lines);

    printf("normalized ratings written: %" PRIu64 " lines -> %s\n", out_lines, ratings_out_target);

    //
    // Write bmhid-otherid.out to its temp file.
    //
    out_fp = open_temp(bmhid_map_path);
    for (size_t i = 0; i < num_uniques; i++)
    {
        // "bmhid,original_eltid" — same content as the old script's output.
        if (fprintf(out_fp, "%u,%" PRIu64 "\n", (uint32_t) (i + 1), uniques[i]) < 0)
            die("Error writing %s. Exiting.", bmhid_map_path);
    }

    //
    // Write elements.out (product file with the first column remapped to
    // bmhid, keeping only rated products). If the product file is missing,
    // warn and skip — unlike the old script, we never clobber an existing
    // elements.out with an empty file.
    //
    fp = fopen(product_file, "r");
    if (fp == NULL)
    {
        printf("WARNING: product file %s not found; skipping elements.out "
               "(any existing %s is left alone).\n", product_file, elements_path);
    }
    else
    {
        out_fp = open_temp(elements_path);
        size_t elts_written = 0;

        while ((line_length = getline(&line, &line_capacity, fp)) != -1)
        {
            size_t len = strip_eol(line, (size_t) line_length);
            if (len == 0)
                continue;

            // First field up to the first comma is the original product id.
            char *comma = memchr(line, ',', len);
            if (comma == NULL)
                continue;   // no id field: skip (same as the old awk's $1-in-ids test)

            uint64_t orig_id;
            if (!parse_uint_field(line, comma, &orig_id))
                continue;   // e.g. the "movieId" header line

            elt_entry_t *e = hash_find(&hash, orig_id);
            if (e == NULL)
                continue;   // product not in the ratings file: drop (inner-join semantics)

            // "bmhid" + the rest of the line verbatim (commas in quoted
            // titles included — the remainder is copied as-is, exactly like
            // the old awk's $1 replacement + print).
            if (fprintf(out_fp, "%u", e->bmhid) < 0)
                die("Error writing %s. Exiting.", elements_path);
            if (fwrite(comma, 1, len - (size_t) (comma - line), out_fp)
                != len - (size_t) (comma - line))
                die("Error writing %s. Exiting.", elements_path);
            if (fputc('\n', out_fp) == EOF)
                die("Error writing %s. Exiting.", elements_path);
            elts_written++;
        }
        fclose(fp);

        printf("elements written: %zu products -> %s\n", elts_written, elements_path);
    }

    free(line);

    //
    // Everything validated: rename all temps into place.
    //
    rename_temps();

    printf("*** Done normalizing: %" PRIu64 " ratings, %zu unique elts ***\n",
           num_data_lines, num_uniques);

    free(uniques);
    free(keys);
    free(ratings);
    free(hash.entries);

    return 0;
}

// end normalize.c