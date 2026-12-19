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
//
// This file is part of bemorehuman. See https://bemorehuman.org

#include "valgen.h"

//
// This is the valence generator.
//
// Read ratings from flat file then create a
// valence flat file where each line is like:
//
// "15","392","6","-0.800000","5.800000","-0.309839","f"
//

// Static prototypes.
static void test_spearman(void);


// Globals.
uint8_t g_ratings_scale = 32;

// Sanity test for spearman math.
static void test_spearman(void)
{
    double spear;
    int n,  elt1, elt2;

    // Elt pair we're going to test for has 10 ratings pairs.
    elt1 = 1;
    elt2 = 2;
    n = 10;
    uint8_t bx[20] =
        {1, 1, 1, 1, 1, 1, 1, 1, 2, 1, 2, 3, 5, 4, 3, 3, 5, 4, 1, 1};
    spear = spearman(n, bx);
    syslog(LOG_INFO, "spearman for (%d,%d) is %8.6f", elt1, elt2, spear);
    assert (fabs((double) 0.916534 - spear) < 0.000001);

    // Elt pair we're going to test for has 16 ratings pairs.
    elt1 = 1;
    elt2 = 3;
    n = 16;
    uint8_t cx[32] =
        {4, 4, 1, 2, 1, 2, 4, 3, 1, 1, 3, 3, 3, 3, 4, 4, 4, 1, 5, 5, 1, 1, 3, 2, 5, 4, 1, 2, 4, 4, 1, 1};
    spear = spearman(n, cx);
    syslog(LOG_INFO, "spearman for (%d,%d) is %8.6f", elt1, elt2, spear);
    assert (fabs((double) 0.770305 - spear) < 0.000001);

    // Elt pair we're going to test for has 7 ratings pairs.
    elt1 = 1;
    elt2 = 11;
    n = 7;
    uint8_t dx[14] =
        {1, 1, 1, 1, 5, 4, 3, 3, 5, 3, 1, 2, 1, 1};
    spear = spearman(n, dx);
    syslog(LOG_INFO, "spearman for (%d,%d) is %8.6f", elt1, elt2, spear);
    assert (fabs((double) 0.908025 - spear) < 0.000001);

    // Elt pair we're going to test for has 48 ratings pairs.
    elt1 = 199;
    elt2 = 270;
    n = 48;
    uint8_t ex[96] =
        {4, 5, 5, 5, 4, 4, 3, 5, 1, 5, 4, 3, 2, 4, 4, 2, 4, 4, 3, 5, 3, 5, 3, 5, 3, 4, 4, 4, 4, 5, 5, 5, 4, 4,
         5, 5, 5, 3, 4, 5, 2, 5, 5, 4, 4, 4, 4, 5, 4, 1, 4, 3, 3, 5, 4, 5, 4,
         5, 4, 4, 5, 4, 2, 5, 4, 4, 4, 4, 1, 5, 4, 5, 5, 5, 4, 3, 3, 5, 3, 5, 4, 5, 5, 5, 3, 5, 4, 4, 3, 4, 3,
         5, 5, 5, 4, 2};
    spear = spearman(n, ex);
    syslog(LOG_INFO, "spearman for (%d,%d) is %8.6f", elt1, elt2, spear);
    assert (fabs(-0.221844 - spear) < 0.000001);
} // end test_spearman()


//
// Begin thread-specific stuff.
//
Rating *br, *brds;       // brds is the Differently Sorted BR
uint32_t *br_index;      // index into big_rat
uint32_t *br_index_end;  // one-past-last row of each user's segment in br
uint32_t *user_seglen;   // rows per user in br

// Per-thread work range: elements [start, end), end exclusive.
typedef struct {
    uint32_t id;
    uint32_t start;
    uint32_t end;
} thread_range_t;

// Each thread computes a portion of the g_elements and subsequent valences.
static void *partial_elements(void *args)
{
    thread_range_t *const range = (thread_range_t *) args;
    const uint32_t myid = range->id;
    uint32_t el1;

    syslog(LOG_INFO, "in partial_elements, thread %u handles elements %u-%u",
           myid, range->start, range->end > range->start ? range->end - 1 : 0);

    // Iterate over the x-valence-valences
    for (el1 = range->start; el1 < range->end; el1++)
    {
        buildValsInit(myid);

        // Build (x,y) elts.
        build_pairs(myid, el1);

        // Build (x.y) valences & output them to csv.
        buildValences(myid, el1);
    }
    close_valence_files(myid);
    return (void *) NULL;
} // end partial_elements()


// Generate the valences.
int main(int argc, char **argv)
{
    // Set up logging.
    openlog("valgen", LOG_PID | LOG_NDELAY, LOG_LOCAL0);
    setlogmask(LOG_UPTO (LOG_INFO));

    printf("*** Starting valence generation...\n");
    syslog(LOG_INFO, "*** Beginning valgen's main:  Begin loading ratings data.");

    // Do some statistics sanity checking
    test_spearman();

    // Set up globals we'll need.
    load_config_file();

    // Use getopt to help manage the options on the command line.
    int opt;
    while ((opt = getopt(argc, argv, "r:")) != -1)
    {
        switch (opt)
        {
            case 'r':   // -r N: the ratings file is on a 1..N scale. Valgen
                        // normalizes ratings internally to 32 buckets (see
                        // big_rat.c) and computes valences in that 32-bucket
                        // space — valences.out is NOT on the 1..N scale.
                if (strtol(optarg, NULL, 10) < 2 || strtol(optarg, NULL, 10) > MAX_BUCKETS)
                {
                    printf("Error: the argument for -r should be > 1 and < 33 instead of %s. Exiting. ***\n", optarg);
                    exit(EXIT_FAILURE);
                }
                g_ratings_scale = (uint8_t) atoi(optarg);
                printf("*** Starting valgen: input ratings are on a %d-bucket scale; normalizing internally to 32 buckets ***\n", g_ratings_scale);
                goto forreal;
            default:
                printf("Don't understand. Check args. \n");
                fprintf(stderr, "Usage: %s [-r inputscale]\n", argv[0]);
                exit(EXIT_FAILURE);
        } // end switch
    } // end while

    forreal:

    if (BE.num_elts == 0)
    {
        syslog(LOG_CRIT, "*** Exiting valgen because num_elts is a null pointer or 0.");
        exit(-1);
    }

    // Declare time vars.
    long long start, finish;

    syslog(LOG_INFO, "BE.num_elts is %" PRIu64, BE.num_elts);

    // Begin big_rat stuff: initialise the big_rat.
    big_rat_init();

    // Record the start time.
    start = current_time_millis();

    // This call loads up big_rat and big_rat_ds with ratings.
    big_rat_pull_from_flat_file();

    // This will dump the big_rat and big_rat_index in binary form for later reading by recgen.
    export_br();

    if (NULL == br || NULL == brds)
    {
        syslog(LOG_CRIT, "ERROR in main() where at least one of the big_rat structures wasn't allocated. Exiting.");
        exit(-1);
    }
    // Record the end time.
    finish = current_time_millis();
    syslog(LOG_INFO, "Time to do big_rat and big_rat_ds load: %d milliseconds", (int) (finish - start));
    // End big_rat stuff: initialise the big_rat.

    // NOTE: The rats in big_rat are sorted by userid then elt which is the required sorting for valgen.
    // The rats in big_rat_ds are sorted by elt then userid.
    // Ignore redundant because it won't matter too much.
    // Call buildVals which is entry into valence generation (Assume no intersection bits.)

    // We can't keep all pairs and valences in RAM simultaneously. So, valgen has now been refactored
    // from: allocate all mem for pairs & vals --> build all pairs --> build all valences --> print out valences
    // to: foreach x (allocate enough mem for (x,y) --> build (x,y) elts --> build (x.y) valences --> print out valences)

    // Allocate g_elements.
    // The +1 below is so we can address the index by the y value and basically ignore the 0th position.
    // NOTE: For multithreading, each thread needs its own g_pairs.
    int i, j;
    for (i = 0; i < NTHREADS; i++)
    {
        g_pairs[i] = (pair_t *) calloc((size_t) BE.num_elts + 1, sizeof(pair_t));

        if (g_pairs[i] == 0)
        {
            syslog(LOG_ERR, "ERROR: Out of memory when creating g_pairs[%d].", i);
            exit(1);
        }

        // Compact per-element co-rater counts (1 byte each) — see the pair_t note in valgen.h.
        g_num_rat[i] = (uint8_t *) calloc((size_t) BE.num_elts + 1, sizeof(uint8_t));

        if (g_num_rat[i] == 0)
        {
            syslog(LOG_ERR, "ERROR: Out of memory when creating g_num_rat[%d].", i);
            exit(1);
        }

        // Touched-y list per x: build_pairs() records every y it writes so
        // buildValsInit() can clear only those, instead of memset-ing the
        // whole array per x.
        g_touched[i] = (uint32_t *) calloc((size_t) BE.num_elts + 1, sizeof(uint32_t));

        if (g_touched[i] == 0)
        {
            syslog(LOG_ERR, "ERROR: Out of memory when creating g_touched[%d].", i);
            exit(1);
        }

        // Emit list per x: the touched y's whose co-rater count passed the
        // emission threshold; buildValences() radix-sorts and walks only
        // these. Plus a scratch buffer of the same size for the sort.
        g_emit[i] = (uint32_t *) calloc((size_t) BE.num_elts + 1, sizeof(uint32_t));

        if (g_emit[i] == 0)
        {
            syslog(LOG_ERR, "ERROR: Out of memory when creating g_emit[%d].", i);
            exit(1);
        }

        g_emit_tmp[i] = (uint32_t *) calloc((size_t) BE.num_elts + 1, sizeof(uint32_t));

        if (g_emit_tmp[i] == 0)
        {
            syslog(LOG_ERR, "ERROR: Out of memory when creating g_emit_tmp[%d].", i);
            exit(1);
        }
    } // end for loop across number of threads

    // Check if output dir exists and if it doesn't, create it.
    if (!check_make_dir(BE.working_dir))
    {
        syslog(LOG_CRIT, "Can't create directory \"%s\" so exiting. More details might be in stderr.", BE.working_dir);
        exit(-1);
    }

    // Begin multithread support: each thread tackles a portion of the el1 values.
    //
    // Element ids are heavily skewed in workload: low ids are popular elements
    // with many co-raters (measured ~6:1 between the busiest and quietest
    // equal-count slice on real data), so splitting by element count leaves
    // most threads idle while the thread holding the popular elts grinds.
    // Instead, weight each element by the sum of its raters' rating-segment
    // lengths — a proxy for both build_pairs' skip/scan cost and
    // buildValences' candidate count — and cut NTHREADS contiguous ranges of
    // roughly equal weight. Ranges stay contiguous and globally ascending, so
    // the brds walkers stay monotonic and valences.out stays byte-identical.
    uint64_t *weights = calloc((size_t) BE.num_elts + 1, sizeof(uint64_t));
    if (weights == NULL)
    {
        syslog(LOG_CRIT, "Out of RAM. Can't allocate weights. Exiting.");
        exit(-1);
    }

    // One walk of the brds (sorted by eltid then userid): every row is one
    // (x, rater) incidence, so summing the rater's segment length per row
    // gives exactly the sum-of-seglens over the users who rated x.
    for (uint64_t wr = 0; wr < BE.num_ratings; wr++)
        weights[brds[wr].eltid] += user_seglen[brds[wr].userId];

    uint64_t total_weight = 0;
    for (uint64_t e = 1; e <= BE.num_elts; e++)
        total_weight += weights[e];

    pthread_t thread_id[NTHREADS];
    thread_range_t thread_args[NTHREADS];

    uint32_t e_walker = 1;
    uint64_t accum = 0;
    for (i = 0; i < NTHREADS; i++)
    {
        thread_args[i].id = (uint32_t) i;
        thread_args[i].start = e_walker;
        if (i == (NTHREADS - 1))
        {
            // Last thread takes the remainder.
            thread_args[i].end = (uint32_t) BE.num_elts + 1;
        }
        else
        {
            const uint64_t cutoff = total_weight * (uint64_t) (i + 1) / (uint64_t) NTHREADS;
            while (e_walker <= BE.num_elts && accum < cutoff)
            {
                accum += weights[e_walker];
                e_walker++;
            }
            thread_args[i].end = e_walker;
        }
        syslog(LOG_INFO, "thread %d: elements %u-%u (cumulative weight %" PRIu64 " of %" PRIu64 ")",
               i, thread_args[i].start,
               thread_args[i].end > thread_args[i].start ? thread_args[i].end - 1 : 0,
               accum, total_weight);
    }

    for(i = 0; i < NTHREADS; i++)
    {
        syslog(LOG_INFO,"starting thread %d (should be 0-%d)", i, NTHREADS - 1);
        pthread_create( &thread_id[i], NULL, partial_elements, &thread_args[i]);
    }
    for(j = 0; j < NTHREADS; j++)
    {
        pthread_join(thread_id[j], NULL);
    }
    // End multithread stuff.

    free(weights);
    
    // Clean up

    // Thread-specific cleanup
    char vlist[NTHREADS * 16] = "";
    char vname[16] = "";
    for (i = 0; i < NTHREADS; i++)
    {
        // Free the pairs structure we allocated.
        if (g_pairs[i]) free(g_pairs[i]);
        if (g_num_rat[i]) free(g_num_rat[i]);
        if (g_touched[i]) free(g_touched[i]);
        if (g_emit[i]) free(g_emit[i]);
        if (g_emit_tmp[i]) free(g_emit_tmp[i]);

        // Build the string for the big cat command.
        sprintf(vname, "%s%d ", "valences.out", i);
        strlcat(vlist, vname, sizeof(vlist));
    }

    // Need to cd to the dir, cat the files, then remove intermediate files.
    int status;
    char couple[4096];

    // Remove the intermediate files as well.
    sprintf(couple, "cd %s; cat %s> valences.out; rm %s", BE.working_dir, vlist, vlist);

    // Execute the cat command
    status = system(couple);
    if (status)
        syslog(LOG_ERR, "status from ---%s--- is %d", couple, status);

    // Create a small file to store the num_confident_valences. The threads
    // already counted their own emitted valences, so sum those instead of
    // re-reading and re-counting the merged valences.out.
    char outfile_str[512];
    sprintf(outfile_str, "%s/%s", BE.working_dir, "num_confident_valences.out");
    FILE *outfile = fopen(outfile_str, "w");
    if (outfile == NULL)
    {
        printf("Error: unable to open output file %s\n. Exiting.", outfile_str);
        syslog(LOG_ERR, "Unable to open file %s", outfile_str);
        exit(-1);
    }

    long int ncv_lines = 0;
    for (i = 0; i < NTHREADS; i++)
        ncv_lines += (long int) g_ncv_count[i].count;

    printf("num_confident_valences is %li\n", ncv_lines);
    syslog(LOG_INFO, "num_confident_valences is %li", ncv_lines);

    // Write the final value of the counter to the output file.
    fprintf(outfile, "%li", ncv_lines);

    fclose(outfile);

    // Record the end time.
    finish = current_time_millis();
    printf("*** Done generating valences.\n");
    syslog(LOG_INFO, "*** Done generating valences! It took %d seconds.",(int) ((finish - start) / 1000) );

    return (0);
} // end main()
