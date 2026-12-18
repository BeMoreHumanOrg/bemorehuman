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
static __thread prediction_t **g_theap;      // Top-k heap of pointers into g_workingset for the recs path.
static __thread size_t g_theap_cap;          // Allocated capacity of g_theap.
static __thread bool g_sorted_checks_done;   // Have we verified the segment-sort invariants yet?
static __thread bool g_bb_sorted;            // Are bb segments eltid-sorted? (gates the section-2 binary search)
static __thread bool g_bb_ds_sorted;         // Are bb_ds segments eltid-sorted? (gates the section-1 binary search)
#else
static prediction_t *g_workingset;  // The workingset is the working area where we build up the predictions.
static uint32_t *g_touched;         // Indices into g_workingset that tally() accumulated into this request.
static size_t g_touched_count;      // Number of valid entries in g_touched.
static prediction_t **g_theap;      // Top-k heap of pointers into g_workingset for the recs path.
static size_t g_theap_cap;          // Allocated capacity of g_theap.
static bool g_sorted_checks_done;   // Have we verified the segment-sort invariants yet?
static bool g_bb_sorted;            // Are bb segments eltid-sorted? (gates the section-2 binary search)
static bool g_bb_ds_sorted;         // Are bb_ds segments eltid-sorted? (gates the section-1 binary search)
#endif


static bool pcr_created = false;  // Have we populated the pre-calculated ratings yet?

static const valence_t *seg_lower_bound(const valence_t *lo, const valence_t *hi, exp_elt_t target);

static int pcrx[256][32];    // Pre-calculated rating of x = (y - b)/m
static int pcry[256][32];    // Pre-calculated rating of y = mx + b


void create_workingset(size_t num_recs)
{
    g_workingset = malloc(num_recs * sizeof(prediction_t));
    g_touched = malloc(num_recs * sizeof(uint32_t));
    g_theap = NULL;
    g_theap_cap = 0;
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

// Same comparison, for qsort() over arrays of prediction_t* (the top-k heap).
static int predcmp_pp(const void *p1, const void *p2)
{
    return predcmp(*(prediction_t *const *) p1, *(prediction_t *const *) p2);
} // end predcmp_pp()

//
// Top-k heap helpers. The heap holds prediction_t* pointers into the workingset,
// ordered so the root is the WORST held candidate under predcmp() (every parent
// is worse-than-or-equal to its children; predcmp() < 0 means "better"). We only
// ever need the num_recs best entries, so keeping a heap of size num_recs and
// discarding everything else replaces the old full sort of the touched set:
// O(touched) instead of O(touched log touched), with no compaction copy.
//
static void heap_sift_up(size_t i)
{
    prediction_t **const h = g_theap;
    prediction_t *const v = h[i];
    while (i > 0)
    {
        const size_t p = (i - 1) / 2;
        // The root holds the WORST candidate, so a worse element must bubble up:
        // swap while v is worse than its parent (predcmp() > 0 means "worse").
        if (predcmp(v, h[p]) <= 0)   // v is not worse than its parent: invariant holds
            break;
        h[i] = h[p];
        i = p;
    }
    h[i] = v;
} // end heap_sift_up()

static void heap_sift_down(size_t i, size_t n)
{
    prediction_t **const h = g_theap;
    prediction_t *const v = h[i];
    for (;;)
    {
        const size_t l = 2 * i + 1;
        if (l >= n)
            break;
        const size_t r = l + 1;
        // The worse of the two children (predcmp() > 0 means "worse").
        const size_t c = (r < n && predcmp(h[r], h[l]) > 0) ? r : l;
        if (predcmp(v, h[c]) >= 0)   // v is as bad as or worse than the child: invariant holds
            break;
        h[i] = h[c];
        i = c;
    }
    h[i] = v;
} // end heap_sift_down()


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
                        int *count_out,
                        bool ds_sorted,
                        bool bb_sorted)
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
            if (ds_sorted)
            {
                // The segment is sorted by eltid (x) ascending, so binary search
                // for the target instead of scanning the whole segment:
                // O(log count) instead of O(count) per rating. (x,y) pairs are
                // unique, but scan forward anyway in case of duplicates.
                const valence_t *hit = seg_lower_bound(start_ptr, end_ptr, target);
                while (hit < end_ptr && GET_ELT(hit->eltid) == target)
                {
                    // We are solving for x, so we want x = (y - b) / m
                    rating = pcrx[hit->soindex][user_rating - 1];
                    accum += (uint32_t) rating;
                    count++;
                    hit++;
                }
            }
            else
            {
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
            }
        } // end if y_start not 0

        // Section 2: valences (uR, y) — we are solving for y.
        const bb_ind_t  x_start = bind_seg[user_rated];
        if (x_start.offset != UINT64_MAX)
        {
            const valence_t *const start_ptr = &bb[x_start.offset];
            const valence_t *const end_ptr = start_ptr + x_start.count;
            if (bb_sorted)
            {
                // The segment is sorted by eltid (y) ascending (export_beast()
                // sorts segments at export time), so binary search for the
                // target instead of scanning the whole segment: O(log count)
                // instead of O(count) per rating. (x,y) pairs are unique, but
                // scan forward anyway in case of duplicates.
                const valence_t *hit = seg_lower_bound(start_ptr, end_ptr, target);
                while (hit < end_ptr && GET_ELT(hit->eltid) == target)
                {
                    // We are solving for y, so we want y = mx + b. Scaling is correct.
                    rating = pcry[hit->soindex][user_rating - 1];
                    accum += (uint32_t) rating;
                    count++;
                    hit++;
                }
            }
            else
            {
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
            }
        } // end if x_start not 0
    } // end for loop across user's ratings

    *accum_out = accum;
    *count_out = count;
} // end tally_point()


// First position in [lo, hi) whose eltid is >= target. Assumes eltid is
// non-decreasing across the range (the bb_ds segment-sort invariant).
static const valence_t *seg_lower_bound(const valence_t *lo, const valence_t *hi, exp_elt_t target)
{
    while (lo < hi)
    {
        const valence_t *const mid = lo + (size_t) ((hi - lo) / 2);
        if (GET_ELT(mid->eltid) < target)
            lo = mid + 1;
        else
            hi = mid;
    }
    return lo;
} // end seg_lower_bound()

// True if every non-empty segment of arr (segmented by bind_seg) has
// non-decreasing eltid across the segment.
static bool segments_sorted_by_eltid(const valence_t *arr, const bb_ind_t *bind_seg)
{
    for (uint64_t e = 1; e <= BE.num_elts; e++)
    {
        const bb_ind_t seg = bind_seg[e];
        if (seg.offset == UINT64_MAX || seg.count < 2)
            continue;
        const valence_t *p = &arr[seg.offset];
        const valence_t *const end = p + seg.count;
        exp_elt_t prev = GET_ELT(p->eltid);
        for (p++; p < end; p++)
        {
            const exp_elt_t cur = GET_ELT(p->eltid);
            if (cur < prev)
                return false;
            prev = cur;
        }
    }
    return true;
} // end segments_sorted_by_eltid()

// bb_ds segments are eltid-sorted only when the beast was built through the
// sorting load path (populate_ds() sorts bb_ds by (y, x)); bb segments are
// eltid-sorted only in caches exported since export_beast() grew the
// sort_bb_segments() step. Caches from unsorted sources would silently break
// the binary-search paths, so verify both invariants once, lazily, on the
// first point query — one linear pass over each array (a second or two even
// at a billion valences), once per process/thread. An invariant that fails
// falls back to the linear scan permanently.
static void check_point_query_invariants(const valence_t *bb, const bb_ind_t *bind_seg,
                                         const valence_t *bb_ds, const bb_ind_t *bind_seg_ds)
{
    g_bb_sorted = segments_sorted_by_eltid(bb, bind_seg);
    g_bb_ds_sorted = segments_sorted_by_eltid(bb_ds, bind_seg_ds);
    g_sorted_checks_done = true;
    syslog(LOG_INFO, "bb segment-sort invariant %s, bb_ds segment-sort invariant %s; point queries %s binary search where it holds.",
           g_bb_sorted ? "holds" : "FAILS", g_bb_ds_sorted ? "holds" : "FAILS",
           (g_bb_sorted || g_bb_ds_sorted) ? "will use" : "will not use");
} // end check_point_query_invariants()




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

        // clean up target_pop
        if (target_pop < LOWEST_POP_NUMBER || target_pop > HIGHEST_POP_NUMBER)
            target_pop = LOWEST_POP_NUMBER;

        // Fused composite + top-k selection. Walk the entries tally() touched,
        // compute each prediction on the fly, and keep the num_recs best that
        // pass the popularity filter in a small heap of pointers into the
        // workingset (root = worst held). This replaces composite() + the
        // compaction copy + a full qsort of the touched set: O(touched) instead
        // of O(touched log touched) — the sort used to dominate requests once
        // the touched set grew past a few tens of thousands of entries — and it
        // never copies the touched entries at all.
        //
        // The popularity filter is independent of the sort key, so "top num_recs
        // of the fully sorted list that pass the filter" is exactly "top
        // num_recs by (rating, rating_count) among filter-passers", which is
        // what the heap keeps. predcmp() returns 0 for complete ties; the old
        // qsort ordered such ties arbitrarily and so does this — the set of
        // recommendations returned is identical.
        const size_t k = (num_recs > 0) ? (size_t) num_recs : 0;
        if (g_theap_cap < k)
        {
            g_theap = realloc(g_theap, k * sizeof(prediction_t *));
            g_theap_cap = k;
        }
        size_t heap_n = 0;
        for (size_t t = 0; t < g_touched_count; t++)
        {
            prediction_t *const ws = &g_workingset[g_touched[t]];
            // Composite this entry (this is the old composite() pass, fused in):
            // touched entries always have rating_count >= 1, but keep the guard
            // for exact behavioral parity with the old code.
            ws->rating = (ws->rating_count < MIN_VALENCES_FOR_PREDICTIONS)
                       ? -10
                       : (int16_t) bmh_round(ws->rating_accum / (double) ws->rating_count);
            if (pop[ws->elementid] > target_pop)
                continue;   // filtered out: never a candidate
            if (heap_n < k)
            {
                g_theap[heap_n++] = ws;
                heap_sift_up(heap_n - 1);
            }
            else if (predcmp(ws, g_theap[0]) < 0)   // ws is better than the worst held
            {
                g_theap[0] = ws;
                heap_sift_down(0, heap_n);
            }
        } // end for loop across touched entries

        // Order the held candidates best-first and copy them out.
        qsort(g_theap, heap_n, sizeof(prediction_t *), predcmp_pp);

        i = 0;
        for (size_t t = 0; t < heap_n && i < num_recs; t++)
        {
            recs[i].elementid = g_theap[t]->elementid;
            recs[i].rating = g_theap[t]->rating;
            recs[i].rating_accum = g_theap[t]->rating_accum;
            recs[i].rating_count = g_theap[t]->rating_count;
            i++;
        } // end for loop copying heap contents into recs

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
        if (!g_sorted_checks_done)
            check_point_query_invariants(bb, bind_seg, bb_ds, bind_seg_ds);

        uint32_t accum;
        int count;
        tally_point(bb, bind_seg, bb_ds, bind_seg_ds, rat_length, ur, eltid, &accum, &count,
                    g_bb_ds_sorted, g_bb_sorted);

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

