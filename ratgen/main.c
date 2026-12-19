// SPDX-FileCopyrightText: 2022 Brian Calhoun <brian@bemorehuman.org>
//
// SPDX-License-Identifier: MIT
//
// MIT License
//
// Permission is hereby granted, free of charge, to any person obtaining a copy
// of this software and associated documentation files (the "Software"), to deal
// in the Software without restriction, including without limitation the rights
// to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
// copies of the Software, and to permit persons to whom the Software is
// furnished to do so, subject to the following conditions:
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
//
// This file is part of bemorehuman. See https://bemorehuman.org

#include "ratgen.h"

//
//  This is the bemorehuman ratings generator (ratgen) which takes event/listen/click data and translates them into implicit ratings.
//
//  Implicit ratings are simply precursors to recommendations. Part of a chain or pipeline. The output of ratgen are "ratings" which
//  are used as inputs to the next part of the pipeline: valgen (valence generation).
//
//  If you have explicit ratings such as from a 5-star rating system those can be used as inputs to valgen, and you don't need ratgen.
//  2 usage models:
//
//    - events file -----> ratgen --> valgen --> recgen --> recommendations to end users  OR
//    - existing ratings -----------> valgen --> recgen --> recommendations to end users
//
// NOTE: We're using the term "event" to mean purchase, or click, or listen, etc. Use ratgen for when you don't have explicit ratings
// data, but do have implicit ratings data expressed through purchases, clicks, listens, etc.
//
// NOTE: We use the term "element" to mean a product, a video, a song, or anything that can be recommended. These are the things for
// which we create implicit ratings in ratgen.
//
//
// Input to ratgen is an events.txt file where each line is of the form
//    <integer personid>   <integer elementid>
//
// NOTE: The two fields in this file need to be tab separated.
//
// Example:
//  3    100
//  341  3872
//  341  12
//   ...
//
// General plan:
// - Begin reading events file.
// -- Find the (max number of events of any particular elt for each person: max_event_count).
// -- iterate over all distinct elts evented by this person.
// --- find the (event_count / max_event_count) for each plu
// --- map that ratio to one of the 32 implicit rating bands
// --- we now have an implicit rating for that person / product
// --- persist the rating info

// To compute a person's rating for a particular element, take event_count / max_event_count. Note that max_event_count will be
// different for each person. Where does that percentage fall? The majority of hits will likely be in the early bands. For example
// if ratio < 0.03125, that means a rating of 1.
//
// Implicit rating bands: rating k+1 when event_ratio is in [k/32, (k+1)/32), with ratio == 1.0
// mapping to rating 32. All boundaries are k/32, so the band lookup is exact math: multiplying a
// float ratio by 32 is an exact exponent bump (no rounding), so truncation of ratio * 32.0 is the
// band index.
#define RATING_BANDS 32

//
// LSD radix sort of packed 64-bit keys, up to 4 passes of 16 bits each.
//
// Keys are packed as (personid << 32) | eltid, both fields unsigned, so sorting the packed keys
// yields exactly the ordering the old eventcmp() callback produced. Tie order within equal keys
// doesn't matter: identical (personid, eltid) pairs collapse into a single freq count downstream.
//
// Passes whose digit is zero for every key are exact no-ops and get skipped:
// pass 1 covers the high half of eltid (key bits 16-31) and pass 3 the high
// half of personid (key bits 48-63), so when the max values fit in 16 bits
// those passes can't do work. (Passes 0 and 2 cover the low halves, which are
// essentially always non-zero, so they always run.) LSD radix stays correct
// without constant digits — they contribute nothing to the ordering.
//
// keys and tmp must each hold n uint64_t's. With an even pass count the sorted
// data ends up back in the buffer keys originally pointed at; with an odd
// count (e.g. 3 passes after skipping pass 1) it ends up in tmp, so it's
// copied back for the caller.
//
static void radix_sort_u64(uint64_t *keys, uint64_t *tmp, uint32_t n,
                           uint32_t max_personid, uint32_t max_eltid)
{
    const bool run_pass[4] = {
        true,                        // pass 0: eltid bits 0-15
        max_eltid >= (1u << 16),    // pass 1: eltid bits 16-31
        true,                        // pass 2: personid bits 0-15
        max_personid >= (1u << 16)  // pass 3: personid bits 16-31
    };

    uint32_t *count = (uint32_t *) malloc(65536 * sizeof(uint32_t));
    if (count == NULL)
    {
        syslog(LOG_ERR, "Ran out of RAM allocating radix sort counters. Exiting.");
        exit(-1);
    }

    uint64_t *src = keys;
    uint64_t *dst = tmp;
    uint32_t passes_run = 0;

    for (int pass = 0; pass < 4; pass++)
    {
        if (!run_pass[pass])
            continue;

        int shift = pass * 16;

        memset(count, 0, 65536 * sizeof(uint32_t));
        for (uint32_t i = 0; i < n; i++)
            count[(src[i] >> shift) & 0xFFFF]++;

        uint32_t sum = 0;
        for (int b = 0; b < 65536; b++)
        {
            uint32_t c = count[b];
            count[b] = sum;
            sum += c;
        }

        for (uint32_t i = 0; i < n; i++)
            dst[count[(src[i] >> shift) & 0xFFFF]++] = src[i];

        uint64_t *t = src;
        src = dst;
        dst = t;
        passes_run++;
    }

    // Odd pass count: the sorted data is in tmp — copy it back to keys.
    if (passes_run & 1)
        memcpy(keys, tmp, (size_t) n * sizeof(uint64_t));

    free(count);
} // end radix_sort_u64()


//
// Parse one NUL-terminated events line into a packed (personid << 32 | eltid)
// key. Same field semantics as the old strtok/strtol pair: personid up to the
// first non-digit; eltid after the first tab (0 if no tab is present).
//
static uint64_t parse_event_line(const char *line)
{
    char *end;
    long personid_tok = strtol(line, &end, 10);
    uint64_t key = ((uint64_t) (uint32_t) personid_tok) << 32;

    while (*end != '\0' && *end != '\t')
        end++;

    if (*end == '\t')
    {
        long eltid_tok = strtol(end + 1, NULL, 10);
        key |= (uint64_t) (uint32_t) eltid_tok;
    }

    return key;
} // end parse_event_line()


// State threaded through the parse loop for the bounds check and the two
// sort optimizations (sortedness for skipping the sort, max field values for
// skipping constant radix digits).
typedef struct {
    uint64_t *events;
    uint32_t num_found;
    uint32_t num_lines;      // allocated line count, for the bounds check
    bool sorted;             // have the keys arrived non-decreasing?
    uint64_t prev_key;
    uint32_t max_personid;
    uint32_t max_eltid;
} parse_state_t;

static void record_event(parse_state_t *st, uint64_t key)
{
    st->events[st->num_found] = key;
    st->num_found++;
    if (st->num_found > st->num_lines)
    {
        syslog(LOG_ERR, "Found more events than we allocated. %u > %u. Exiting.", st->num_found, st->num_lines);
        exit(-1);
    }

    // Non-decreasing keys mean (personid, eltid) sorted order — the sort can
    // be skipped entirely. (Equal keys are fine; ties collapse downstream.)
    if (st->num_found > 1 && key < st->prev_key)
        st->sorted = false;
    st->prev_key = key;

    const uint32_t pid = (uint32_t) (key >> 32);
    const uint32_t elt = (uint32_t) key;
    if (pid > st->max_personid)
        st->max_personid = pid;
    if (elt > st->max_eltid)
        st->max_eltid = elt;
} // end record_event()

int main()
{
    // Set up logging.
    openlog("ratgen", LOG_PID, LOG_LOCAL1);
    setlogmask(LOG_UPTO (LOG_INFO));

    // Declare time variables:
    long long start, finish;

    syslog(LOG_INFO, "***Starting ratgen main");

    // Record the start time:
    start = current_time_millis();

    load_config_file();

    int rating = 0;
    double event_ratio;
    uint32_t personid, event_count;

    FILE *fp;
    char fname[255];
    uint32_t num_lines = 0;
    uint32_t num_found = 0;

    // The events input file, from config. Both the line-counting pass and
    // the parse pass read this one file handle — they used to disagree (the
    // counting pass read working_dir/events.txt while the parse pass read
    // BE.events_file), which only worked because the standard config points
    // both at the same file.
    strlcpy(fname, BE.events_file, sizeof(fname));
    syslog(LOG_INFO, "fname is ---%s---", fname);

    fp = fopen(fname, "r");
    if (fp == NULL) {
        perror("Error opening events file directly");
        return 1;
    }

    // Read through the file in chunks to count newlines.
    size_t cnt_cap = 1 << 20;
    char *cntbuf = (char *) malloc(cnt_cap);
    if (cntbuf == NULL)
    {
        syslog(LOG_ERR, "Ran out of RAM allocating line-count buffer. Exiting.");
        exit(-1);
    }

    size_t nread;
    char last_byte = 0;
    bool read_any = false;
    while ((nread = fread(cntbuf, 1, cnt_cap, fp)) > 0)
    {
        read_any = true;
        for (size_t k = 0; k < nread; k++)
        {
            if (cntbuf[k] == '\n')
                num_lines++;
        }
        last_byte = cntbuf[nread - 1];
    }

    // A final line without a trailing newline is still a line. Counting it
    // here keeps the allocation exact for such files (the parse loop used to
    // write one slot past the allocation for them before bailing out).
    // NOTE: nread is 0 once the loop exits, so track "did we read anything"
    // separately.
    if (read_any && last_byte != '\n')
        num_lines++;

    free(cntbuf);

    syslog(LOG_INFO, "num_lines is %u", num_lines);
    if (0 == num_lines)
    {
        syslog(LOG_ERR, "Couldn't get the num_lines of input file %s. Exiting.", fname);
        exit (-1);
    }

    // Rewind the same handle for the parse pass — no close/reopen, and no
    // chance of the two passes reading different files.
    if (fseek(fp, 0L, SEEK_SET) != 0)
    {
        syslog(LOG_ERR, "ERROR: cannot rewind input file %s", fname);
        exit(1);
    }

    // Malloc num_lines packed 64-bit event keys: (personid << 32) | eltid.
    // The +1 slot is belt-and-braces for the parse loop's post-write bounds
    // check (the counting pass above already counts a trailing newline-less
    // line, so the slack should never be needed).
    uint64_t *events;
    events = (uint64_t *) malloc(((size_t) num_lines + 1) * sizeof(uint64_t));
    if (events == NULL)
    {
        syslog(LOG_ERR, "Ran out of RAM when allocating events structure with %d elts.", num_lines);
        exit(-1);
    }

    // Parse the file in ~1MB blocks instead of line-by-line getline(): lines
    // are parsed directly out of the buffer (~2-3x faster on big files), with
    // any partial line at a block boundary carried over to the next block.
    // While parsing we also track the max personid/eltid (for skipping
    // constant radix digits) and whether the keys arrive non-decreasing (a
    // sorted input lets us skip the sort entirely).
    size_t pbuf_cap = 1 << 20;
    char *pbuf = (char *) malloc(pbuf_cap);
    if (pbuf == NULL)
    {
        syslog(LOG_ERR, "Ran out of RAM allocating parse buffer. Exiting.");
        exit(-1);
    }

    parse_state_t st = {
        .events = events,
        .num_found = 0,
        .num_lines = num_lines,
        .sorted = true,
        .prev_key = 0,
        .max_personid = 0,
        .max_eltid = 0
    };

    size_t carry = 0;   // bytes of a partial line carried at pbuf's front

    for (;;)
    {
        size_t nread = fread(pbuf + carry, 1, pbuf_cap - carry, fp);
        size_t end = carry + nread;

        if (nread == 0 && end > 0)
        {
            // EOF with carried bytes: the file's last line has no trailing
            // newline. Synthesize one so it parses through the same path.
            pbuf[end] = '\n';
            end++;
        }

        size_t pos = 0;
        while (pos < end)
        {
            char *nl = memchr(pbuf + pos, '\n', end - pos);
            if (nl == NULL)
                break;   // partial line: carry it to the next block

            size_t line_start = pos;
            size_t line_len = (size_t) (nl - pbuf) - pos;
            if (line_len > 0 && pbuf[line_start + line_len - 1] == '\r')
                line_len--;   // strip CRLF
            pos = (size_t) (nl - pbuf) + 1;

            // NUL-terminate the line in place (the buffer is scratch) and
            // parse it. Same field semantics as the old getline loop.
            pbuf[line_start + line_len] = '\0';
            record_event(&st, parse_event_line(pbuf + line_start));
        }

        if (nread == 0)
            break;   // EOF: everything parseable has been parsed

        if (pos < end)
        {
            // Carry the partial line to the front of the buffer for the next
            // block, growing the buffer if a single line exceeds it.
            if (end - pos == pbuf_cap)
            {
                pbuf_cap *= 2;
                char *np = (char *) realloc(pbuf, pbuf_cap);
                if (np == NULL)
                {
                    syslog(LOG_ERR, "Ran out of RAM growing parse buffer. Exiting.");
                    exit(-1);
                }
                pbuf = np;
            }
            memmove(pbuf, pbuf + pos, end - pos);
            carry = end - pos;
        }
        else
            carry = 0;
    } // end chunked parse loop

    num_found = st.num_found;
    free(pbuf);

    syslog(LOG_INFO, "We loaded %u events and were expecting %u", num_found, num_lines);

    if (fclose(fp) != 0)
    {
        syslog(LOG_ERR, "Error closing events input file. Exiting.");
        exit(-1);
    }

    // Sort keys by personid, then eltid — unless the file already arrived in
    // that order (checked during parse), in which case the sort is a no-op we
    // can skip entirely. When it does run, constant-digit passes are skipped
    // inside radix_sort_u64() based on the max field values.
    if (st.sorted)
    {
        syslog(LOG_INFO, "events arrived sorted by (personid, eltid); skipping radix sort.");
    }
    else
    {
        uint64_t *sorted_tmp = (uint64_t *) malloc((num_found ? num_found : 1) * sizeof(uint64_t));
        if (sorted_tmp == NULL)
        {
            syslog(LOG_ERR, "Ran out of RAM allocating radix sort scratch. Exiting.");
            exit(-1);
        }
        radix_sort_u64(events, sorted_tmp, num_found, st.max_personid, st.max_eltid);
        free(sorted_tmp);
    }

    // Set up ratings output file.
    strlcpy(fname, BE.ratings_file, sizeof(fname));
    fp = fopen(fname,"w");

    if (NULL == fp)
    {
        syslog(LOG_ERR, "ERROR: cannot open output file %s", fname);
        exit(1);
    }

    // Batch output: accumulate formatted lines and flush in large chunks.
    size_t out_cap = 1 << 20;
    char *out_buf = (char *) malloc(out_cap);
    if (out_buf == NULL)
    {
        syslog(LOG_ERR, "Ran out of RAM allocating output buffer. Exiting.");
        exit(-1);
    }
    size_t out_pos = 0;

    // Append an unsigned 32-bit value in decimal to out_buf.
    #define APPEND_U32(v) \
        do { \
            uint32_t _v = (uint32_t) (v); \
            char _d[12]; \
            int _n = 0; \
            if (_v == 0) _d[_n++] = '0'; \
            while (_v != 0) { _d[_n++] = (char) ('0' + (_v % 10)); _v /= 10; } \
            while (_n != 0) out_buf[out_pos++] = _d[--_n]; \
        } while (0)

    // One reusable scratch buffer for per-person freqs, grown on demand.
    freq_t *freqs = NULL;
    size_t freqs_cap = 0;

    // Walk the sorted keys and count the quantities of items for each person.
    uint32_t i = 0;
    while (i < num_found)
    {
        personid = (uint32_t) (events[i] >> 32);

        // Populate freqs for this person in a single pass. eltids are sorted.
        int freq_ind = -1;
        uint32_t curr_elt = 0;
        uint32_t j = i;
        while (j < num_found && ((uint32_t) (events[j] >> 32)) == personid)
        {
            uint32_t elt = (uint32_t) events[j];

            // Do we have a new elt? freq_ind == -1 means "no elt yet" and
            // must be checked explicitly: eltid 0 is a legitimate value that
            // the curr_elt == 0 sentinel would otherwise miss, which used to
            // write freqs[-1] (heap corruption) on blank lines / eltid-0
            // events.
            if (freq_ind == -1 || curr_elt != elt)
            {
                freq_ind++;
                curr_elt = elt;

                if ((size_t) freq_ind >= freqs_cap)
                {
                    size_t new_cap = freqs_cap ? freqs_cap * 2 : 1024;
                    while ((size_t) freq_ind >= new_cap)
                        new_cap *= 2;
                    freq_t *tmp_freqs = (freq_t *) realloc(freqs, new_cap * sizeof(freq_t));
                    if (tmp_freqs == NULL)
                    {
                        syslog(LOG_ERR, "Ran out of RAM growing freq scratch buffer. Exiting.");
                        exit(-1);
                    }
                    freqs = tmp_freqs;
                    freqs_cap = new_cap;
                }

                // New elt, so set the eltid at the new freq location and start its count at 1
                freqs[freq_ind].eltid = elt;
                freqs[freq_ind].freq = 1;
            }
            else
            {
                // Bump the freq count
                freqs[freq_ind].freq++;
            }
            j++;
        } // end while across events for this person

        i = j;
        uint32_t max_event_count = 0;

        // 1b. Iterate over all distinct eltids evented by this person to get the max_event_count.
        for (int k = 0; k < freq_ind + 1; k++)
        {
            if (freqs[k].freq > max_event_count)
                max_event_count = freqs[k].freq;
        }

        // 1b. Iterate over all distinct eltids evented by this person again.
        for (int k = 0; k < freq_ind + 1; k++)
        {
            event_count = freqs[k].freq;

            // 1.b.1 find the (event_count / max_event_count) for each plu
            event_ratio = (float) event_count / (float) max_event_count;

            // 1.b.2 map the ratio to its 32-band rating band (see RATING_BANDS above)
            rating = (int) (event_ratio * RATING_BANDS) + 1;
            if (rating > RATING_BANDS)
                rating = RATING_BANDS; // ratio == 1.0 exactly

            // 1.b.3 We now have a rating for that person / element

            // 1.b.4 Persist the rating info.
            // Export to flat file: comma-delimited personid, productid, rating
            // Max line is "4294967295,4294967295,32\n" = 25 bytes; 32 covers it with room to spare.
            if (out_pos > out_cap - 32)
            {
                fwrite(out_buf, 1, out_pos, fp);
                out_pos = 0;
            }

            APPEND_U32(personid);
            out_buf[out_pos++] = ',';
            APPEND_U32(freqs[k].eltid);
            out_buf[out_pos++] = ',';
            APPEND_U32(rating);
            out_buf[out_pos++] = '\n';

        } // end for loop across distinct elements for this person

    } // end for loop across distinct people

    if (out_pos > 0)
        fwrite(out_buf, 1, out_pos, fp);

    if (NULL != freqs)
        free(freqs);

    if (NULL != events)
        free(events);

    if (NULL != out_buf)
        free(out_buf);

    if (fclose(fp) != 0)
    {
        syslog(LOG_ERR, "Error closing ratings output file.");
        exit(1);
    }

    // Record the end time:
    finish = current_time_millis();

    syslog(LOG_INFO, "ratgen took %lld millis", finish - start);
    syslog(LOG_INFO, "***Done with ratgen!");

    return (0);
} // end ratgen main()