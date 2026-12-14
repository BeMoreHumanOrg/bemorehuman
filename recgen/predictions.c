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

#include "recgen.h"

//
// This file contains helper functions that relate to predictions.
//

#ifdef USE_FCGI
static __thread prediction_t *g_workingset;  // The workingset is the working area where we build up the predictions.
static __thread uint32_t *g_touched;         // Indices into g_workingset that tally() accumulated into this request.
static __thread size_t g_touched_count;      // Number of valid entries in g_touched.
static __thread prediction_t *g_tsort;       // Compacted copy of the touched entries, for the recs-path sort.
static __thread size_t g_tsort_cap;          // Allocated capacity of g_tsort.
#else
static prediction_t *g_workingset;  // The workingset is the working area where we build up the predictions.
static uint32_t *g_touched;         // Indices into g_workingset that tally() accumulated into this request.
static size_t g_touched_count;      // Number of valid entries in g_touched.
static prediction_t *g_tsort;       // Compacted copy of the touched entries, for the recs-path sort.
static size_t g_tsort_cap;          // Allocated capacity of g_tsort.
#endif


static bool pcr_created = false;  // Have we populated the pre-calculated ratings yet?

static int pcrx[256][32];    // Pre-calculated rating of x = (y - b)/m
static int pcry[256][32];    // Pre-calculated rating of y = mx + b


void create_workingset(size_t num_recs)
{
    g_workingset = malloc(num_recs * sizeof(prediction_t));
    g_touched = malloc(num_recs * sizeof(uint32_t));
    g_tsort = NULL;
    g_tsort_cap = 0;
    g_touched_count = 0;

    // One-time full initialization. init_workingset() resets the entries the previous request's
    // tally() actually touched. The elementid[i] == i + 1 invariant is set here once
    // and is never mutated again.
    for (size_t i = 0; i < num_recs; i++)
    {
        g_workingset[i].rating_count = 0;
        g_workingset[i].elementid =  (exp_elt_t) i + 1;
        g_workingset[i].rating_accum = 0;
        g_workingset[i].rating = -1;
    }
    // NOTE: We don't free this ever because it sticks around forever.
}

static void init_workingset(void)
{
    // Reset only the entries the previous request's tally() touched, then clear the
    // touched list. Untouched entries are already empty (rating_count 0, rating_accum 0,
    // rating -1) from create_workingset()'s one-time init and are never modified.
    for (size_t t = 0; t < g_touched_count; t++)
    {
        prediction_t *ws = &g_workingset[g_touched[t]];
        ws->rating_count = 0;
        ws->rating_accum = 0;
        ws->rating = -1;
    }
    g_touched_count = 0;
} // end ini_workingset()


//
// Compare any two predictions, for use as a callback function by qsort()
//
// Returns -1 if the first rating (recommendation value) is more than the second
//          0 if the ratings are equal
//          1 if the first rating is less than the second rating
// NOTE: this behavior is flipped (normally sort is ascending) so we get the highest
// rating values at beginning of sorted structure
//
static int predcmp(const void *p1, const void *p2)
{
    const prediction_t *x = (const prediction_t *)p1;
    const prediction_t *y = (const prediction_t *)p2;

    // 1. Primary sort: rating (descending)
    if (x->rating > y->rating) return -1;
    if (x->rating < y->rating) return 1;

    // 2. Tie-breaker: rating_count (descending). Favor predictions with higher
    //    ratingCounts b/c they're a bit stronger.
    if (x->rating_count > y->rating_count) return -1;
    if (x->rating_count < y->rating_count) return 1;

    // 3. Complete tie
    return 0;
} // end predcmp()


// Pre-calculate all possible ratings so we don't have to do this when generating each individual rec. 256 possible
// slope-offset pairs and 32 possible ratings values for a total of 8192 possible combinations.
static void create_pcrs(const int8_t *tiny_slopes,
                        const double *tiny_slopes_inv,
                        const int8_t *tiny_offsets)
{
    int counter = 0;
    syslog(LOG_INFO, "....Inside create_pcrs....");
    for (uint8_t i = 0; counter < 256; i++, counter++)   // slope - offset combination
    {
        for (int j = 1; j < 33; j++)   // user-rating
        {
            // pcrx holds the rating of x = (y - b) / m
            // Note: We want to multiply, not divide at this point b/c divide is slower (this code runs a lot)
            // Note: It's important to get the scaling right for all variables. This code is correct!
            double rating = FLOAT_TO_SHORT_MULT * (tiny_slopes_inv[GET_HIGH_4_BITS(i)] * (FLOAT_TO_SHORT_MULT * j
                                                       - tiny_offsets[GET_LOW_4_BITS(i)]));
            rating = (rating < RATINGS_BOUND_LOWER) ? RATINGS_BOUND_LOWER
                    : (rating > RATINGS_BOUND_UPPER) ? RATINGS_BOUND_UPPER : rating;
            pcrx[i][j-1] = (int) bmh_round(rating);

            // pcry holds the rating of y = mx + b.
            rating = j * tiny_slopes[GET_HIGH_4_BITS(i)] + tiny_offsets[GET_LOW_4_BITS(i)];
            rating = (rating < RATINGS_BOUND_LOWER) ? RATINGS_BOUND_LOWER
                    : (rating > RATINGS_BOUND_UPPER) ? RATINGS_BOUND_UPPER : rating;
            pcry[i][j-1] = (int) bmh_round(rating);
        } // end for loop across all possible user-rating values
    } // end for loop across all possible soindex values
    pcr_created = true;
} // end create_pcrs()

// Tally gets called once for each live user and calculates possible recommendation values for the other elements
static void tally(const valence_t *bb,
                  const bb_ind_t *bind_seg,
                  const valence_t *bb_ds,
                  const bb_ind_t *bind_seg_ds,
                  int rat_length,
                  rating_t ur[])
{
    for (int i=0; i < rat_length; i++)
    {
        int rating;
        const valence_t *bb_ptr;
        exp_elt_t prediction_to_make;
        const uint32_t user_rated = ur[i].elementid;
        const uint8_t user_rating = ur[i].rating;

        // There are two similar but different sections of code below. They are separate for increased clarity. Merging would save a little
        // redundancy but add complexity in human understanding. Because this piece is the core of the recommender, let's err
        // on the side of human understanding.

        // First we need to find the (x,uR) valences where x goes from 1 to (uR - 1).
        // Iterate over, e.g., (1..232,233) given 233 as userRated passed in to Tally()

        const bb_ind_t  y_start = bind_seg_ds[user_rated];
        exp_elt_t user_rated_next = user_rated;
        while (UINT64_MAX == bind_seg_ds[++user_rated_next].offset)
            if (user_rated_next == (BE.num_elts - 1)) break;

        // Do we have valences with a user_rated in the y position?
        if (y_start.offset != UINT64_MAX)
        {
            const valence_t *const start_ptr = &bb_ds[y_start.offset];
            const valence_t *const end_ptr = start_ptr + y_start.count;
            for (bb_ptr = start_ptr; bb_ptr < end_ptr; bb_ptr++)
            {
                // Get the prediction_to_make value from the val_key.
                prediction_to_make = GET_ELT(bb_ptr->eltid);

                // We are solving for x, so we want x = (y - b) / m
                rating = pcrx[bb_ptr->soindex][user_rating - 1];
                prediction_t *ws = &g_workingset[prediction_to_make - 1];
                if (ws->rating_count == 0)   // first time this element is touched this request
                    g_touched[g_touched_count++] = (uint32_t) (prediction_to_make - 1);
                ws->rating_accum += rating;
                ws->rating_count++;
            } // end for loop
        } // end if y_start not 0

        // Here we need to do the (uR, y) valences where y goes from uR+1 to NUM_ELTS.
        // Get the starting point of the fixed x value in the Beast.
        const bb_ind_t  x_start = bind_seg[user_rated];
        user_rated_next = user_rated;
        while (UINT64_MAX == bind_seg[++user_rated_next].offset)
            if (user_rated_next == (BE.num_elts - 1)) break;

        // Do we have valences with a user_rated in the x position?
        if (x_start.offset != UINT64_MAX)
        {
            const valence_t *const start_ptr = &bb[x_start.offset];
            const valence_t *const end_ptr = start_ptr + x_start.count;
            for (bb_ptr = start_ptr; bb_ptr < end_ptr; bb_ptr++)
            {
                // Get the prediction_to_make value from the val_key.
                prediction_to_make = GET_ELT(bb_ptr->eltid);

                // We are solving for y, so we want y = mx + b. Scaling is correct.
                rating = pcry[bb_ptr->soindex][user_rating - 1];
                prediction_t *ws = &g_workingset[prediction_to_make - 1];
                if (ws->rating_count == 0)   // first time this element is touched this request
                    g_touched[g_touched_count++] = (uint32_t) (prediction_to_make - 1);
                ws->rating_accum += rating;
                ws->rating_count++;
            } // end for loop across x,y pairs for fixed x = userRated
        } // end if x_start not 0
    } // end for loop across user's ratings
} // end Tally()


// Point-query variant of tally() for the "what is the recommendation for item x
// for user y?" case. It walks the exact same valence segments as tally(), but
// accumulates only the hits for prediction target eltid into two local
// variables instead of scattering into the whole workingset. The math is
// identical (same pcrx/pcry lookups, same uint32 accum, same int count), so the
// resulting rating is bit-identical to tally()+composite()+find_single() — while
// skipping the init_workingset/composite full passes entirely.
static void tally_point(const valence_t *bb,
                        const bb_ind_t *bind_seg,
                        const valence_t *bb_ds,
                        const bb_ind_t *bind_seg_ds,
                        int rat_length,
                        rating_t ur[],
                        int eltid,
                        uint32_t *accum_out,
                        int *count_out)
{
    uint32_t accum = 0;
    int count = 0;

    for (int i=0; i < rat_length; i++)
    {
        int rating;
        const valence_t *bb_ptr;
        exp_elt_t prediction_to_make;
        const uint32_t user_rated = ur[i].elementid;
        const uint8_t user_rating = ur[i].rating;
        const exp_elt_t target = (exp_elt_t) eltid;

        // Section 1: valences (x, uR) — we are solving for x.
        const bb_ind_t  y_start = bind_seg_ds[user_rated];
        if (y_start.offset != UINT64_MAX)
        {
            const valence_t *const start_ptr = &bb_ds[y_start.offset];
            const valence_t *const end_ptr = start_ptr + y_start.count;
            for (bb_ptr = start_ptr; bb_ptr < end_ptr; bb_ptr++)
            {
                prediction_to_make = GET_ELT(bb_ptr->eltid);
                if (prediction_to_make != target)
                    continue;   // not our element: no lookup, no store
                // We are solving for x, so we want x = (y - b) / m
                rating = pcrx[bb_ptr->soindex][user_rating - 1];
                accum += (uint32_t) rating;
                count++;
            } // end for loop
        } // end if y_start not 0

        // Section 2: valences (uR, y) — we are solving for y.
        const bb_ind_t  x_start = bind_seg[user_rated];
        if (x_start.offset != UINT64_MAX)
        {
            const valence_t *const start_ptr = &bb[x_start.offset];
            const valence_t *const end_ptr = start_ptr + x_start.count;
            for (bb_ptr = start_ptr; bb_ptr < end_ptr; bb_ptr++)
            {
                prediction_to_make = GET_ELT(bb_ptr->eltid);
                if (prediction_to_make != target)
                    continue;   // not our element: no lookup, no store
                // We are solving for y, so we want y = mx + b. Scaling is correct.
                rating = pcry[bb_ptr->soindex][user_rating - 1];
                accum += (uint32_t) rating;
                count++;
            } // end for loop across x,y pairs for fixed x = userRated
        } // end if x_start not 0
    } // end for loop across user's ratings

    *accum_out = accum;
    *count_out = count;
} // end tally_point()


// Composite the prediction values.
static void composite(uint64_t num_recs)
{
    (void) num_recs;  // Kept for signature stability; no longer used.

    // Only entries tally() touched have rating_count >= 1 and need a prediction. Untouched
    // entries mean "no prediction" and are never read by the recs path (which sorts only
    // the touched set); the single-rec path is a point query (tally_point) that does not
    // use the workingset at all, so we do not need to scan all num_recs entries here.
    for (size_t t = 0; t < g_touched_count; t++)
    {
        prediction_t *ws = &g_workingset[g_touched[t]];
        if (ws->rating_count < MIN_VALENCES_FOR_PREDICTIONS)
        {
            ws->rating = -10;
            continue;
        }
        ws->rating = (int16_t) bmh_round(ws->rating_accum / (double) ws->rating_count);
    }
} // end composite()




// Param eltid is for the situations when we want to know about a rec for a specific product id.
// Use param target_pop for the situation when we want to get recs from a target popularity bucket (or more popular).
bool predictions(rating_t ur[], int rat_length, prediction_t recs[], int num_recs, int eltid, popularity_t target_pop)
{
    // const long long start = current_time_micros();

    // Get a handle to the combined beast & bind leashes.
    valence_t *bb = bb_leash();
    
    // Get a handle to the bind index.
    const bb_ind_t  *bind_seg = bind_seg_leash();
    
    // Get a handle to the combined beast & bind leashes, DS version.
    valence_t *bb_ds = bb_ds_leash();
    
    // Get a handle to the bind index, DS version.
    const bb_ind_t  *bind_seg_ds = bind_seg_ds_leash();
    
    // Get a handle to the Popularity index.
    const popularity_t *pop = pop_leash();

    const int8_t *tiny_slopes = tiny_slopes_leash();
    const double *tiny_slopes_inv = tiny_slopes_inv_leash();
    const int8_t *tiny_offsets = tiny_offsets_leash();

    // If we haven't created the pre-computed ratings yet, do that. Only need to do this once per valence load, so
    // the creation should really be closer to that. It's here for now just see if it's worth it overall.
    if (!pcr_created) create_pcrs(tiny_slopes,
                                  tiny_slopes_inv,
                                  tiny_offsets);

    // Check for valid ratings passed in.
    if ((NULL == ur) || (0 == rat_length))
    {
        syslog(LOG_ERR, "ERROR: cannot make Predictions for empty UserRating list");
        return (false);
    }
    const int userid = ur[0].userid;
    int i;

    // Are we recommending top numRecs items?
    if (0 == eltid)
    {
        init_workingset();

        tally(bb, bind_seg, bb_ds, bind_seg_ds, rat_length, ur);

        // Now set rating = accum / count.
        composite(BE.num_elts);

        // Compact ONLY the entries tally() touched into a contiguous buffer and sort
        // those. Untouched entries would sort to the bottom (rating -10/-1) and never
        // reach the top num_recs, so excluding them yields identical recommendations
        // while dropping the sort from O(num_elts log num_elts) to O(touched log touched).
        if (g_tsort_cap < g_touched_count)
        {
            g_tsort = realloc(g_tsort, g_touched_count * sizeof(prediction_t));
            g_tsort_cap = g_touched_count;
        }
        for (size_t t = 0; t < g_touched_count; t++)
            g_tsort[t] = g_workingset[g_touched[t]];

#if defined(__NetBSD__) || defined(__FreeBSD__)
        // On NetBSD and FreeBSD, qsort is very slow in this situation. Mergesort is much faster.
        mergesort(g_tsort, g_touched_count, sizeof(prediction_t), predcmp);
#else
        qsort(g_tsort, g_touched_count, sizeof(prediction_t), predcmp);
#endif

        // Walk the sorted touched set, taking the top num_recs that pass the popularity filter.
        int ws_walker = 0;

        i = 0;

        // clean up target_pop
        if (target_pop < LOWEST_POP_NUMBER || target_pop > HIGHEST_POP_NUMBER)
            target_pop = LOWEST_POP_NUMBER;

        while (i < num_recs && (size_t) ws_walker < g_touched_count)
        {
            const exp_elt_t curr_elt = g_tsort[ws_walker].elementid;

            // check to see if the rec to make is in target popularity bucket.
            if (pop[curr_elt] <= target_pop)
            {
                recs[i].elementid = curr_elt;
                recs[i].rating = g_tsort[ws_walker].rating;
                recs[i].rating_accum = g_tsort[ws_walker].rating_accum;
                recs[i].rating_count = g_tsort[ws_walker].rating_count;
                i++;
            }
            ws_walker++;
        } // end while walking numRecs to check for targetPop

        // If fewer than num_recs valid recommendations exist, pad with "no prediction."
        while (i < num_recs)
        {
            recs[i].elementid = 0;
            recs[i].rating = -10;
            recs[i].rating_accum = 0;
            recs[i].rating_count = 0;
            i++;
        }
    } // end if we're recommending numRecs items
    else
    {
        // Point query: "what would user's recommendation be for item x?"
        // tally_point() walks the same valence segments but accumulates only the
        // hits for eltid into locals — the workingset is never touched, so there
        // is no init/composite pass and no find_single scan. The math is
        // identical to the old pipeline.
        uint32_t accum;
        int count;
        tally_point(bb, bind_seg, bb_ds, bind_seg_ds, rat_length, ur, eltid, &accum, &count);

        recs[0].elementid = (exp_elt_t) eltid;
        recs[0].rating_accum = accum;
        recs[0].rating_count = count;
        recs[0].rating = (count < MIN_VALENCES_FOR_PREDICTIONS)
                       ? -10
                       : (int16_t) bmh_round(accum / (double) count);
    } // end else we're trying to find a single rec

    // Clean up the elt recommendations for this user.
    for (i = 0; i < num_recs; i++)
    {
        if ((int) (recs[i].rating) == -10)
        {
            syslog(LOG_WARNING, "WARNING: found a -1 for a prediction for element %d, user %d.",
                   recs[i].elementid, userid);
        }

        recs[i].rating = (int16_t) bmh_round(recs[i].rating / 10.0);
    } // end for loop

    // const long long finish = current_time_micros();
    // syslog(LOG_INFO, "Time to perform Prediction: %d microseconds.", (int) (finish - start));

    return (true);
}// end Predictions()

