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

#include "accuracy.h"

int g_server_location = TEST_LOC_DEV;
static int g_ratings_scale = 5;
static rating_t *g_big_rat = NULL; // this is the valgen-outputted user ratings
static uint32_t *g_big_rat_index = NULL; // this is a person index into g_big_rat
static bool g_group_test = false;
static size_t g_num_testing_people = 0;
static bool g_test_event_call = false;

//
//
// This binary is an executable that does integration testing on bemorehuman.
//
//

// Take in scenario, recs_request_t *, and return json body_content
static void json_serialize(const int scenario, const void *data, char **body_content, size_t *body_len)
{
    char *json = NULL; // Buffer to store serialized data
    switch (scenario)
    {
        case SCENARIO_RECS:
        {
            const recs_request_t *rr = (const recs_request_t *) data;

            if (rr != NULL)
            {
                // 32 non-data bytes/rating_item_t roughly
                json = (char *) malloc(32 * (unsigned) rr->num_ratings * sizeof(rating_item_t) + 400);
            }

            strcpy(json, "{");
            if (data)
            {
                // add personid
                strcat(json, "\"personid\":");
                char char_int[12];
                itoa((signed) rr->personid, char_int);
                strcat(json, char_int);

                // add popularity
                strcat(json, ",\"popularity\":");
                itoa(rr->popularity, char_int);
                strcat(json, char_int);

                // add ratingslist array of objects
                strcat(json, ",\"ratingslist\":[");
                for (int i = 0; i < rr->num_ratings; i++)
                {
                    strcat(json, "{\"elementid\":");
                    itoa((int) rr->ratings_list[i].elementid, char_int);
                    strcat(json, char_int);
                    strcat(json, ",\"rating\":");
                    itoa((int) rr->ratings_list[i].rating, char_int);
                    strcat(json, char_int);
                    strcat(json, "}");

                    if (i < (rr->num_ratings - 1))
                    {
                        // add comma delimiter
                        strcat(json, ",");
                    }
                } // end for loop across the recs to send
                strcat(json, "]");
            } // end if we have any recs to make

            strcat(json, "}");
            // if (json)
            //    printf("JSON out test: ---%s---\n", json); // {"name":"Mash","star":4,"hits":[2,2,1,3]}
            break;
        }
        case SCENARIO_SINGLEREC:
        {
            const recs_request_t *rr = (const recs_request_t *) data;
            json = (char *) malloc(sizeof(rating_item_t) + 400);

            strcpy(json, "{");
            if (data)
            {
                // add personid
                strcat(json, "\"personid\":");
                char char_int[12];
                itoa((signed) rr->personid, char_int);
                strcat(json, char_int);

                // add eltid
                strcat(json, ",\"elementid\":");
                itoa((signed) rr->ratings_list->elementid, char_int);
                strcat(json, char_int);
            } // end if we have any ratings to send

            strcat(json, "}");
            // if (json)
            //    printf("JSON out test: ---%s---\n", json); // {"name":"Mash","star":4,"hits":[2,2,1,3]}
            break;
        }
        case SCENARIO_EVENT:
        {
            const event_t *er = data;
            json = (char *) malloc(sizeof(event_t) + 400);

            strcpy(json, "{");
            if (data)
            {
                // add personid
                strcat(json, "\"personid\":");
                char char_int[12];
                itoa((signed) er->personid, char_int);
                strcat(json, char_int);

                // add eltid
                strcat(json, ",\"eltid\":");
                itoa((signed) er->eltid, char_int);
                strcat(json, char_int);
            } // end if we have any event to send

            strcat(json, "}");
            // if (json)
            //    printf("JSON out test: ---%s---\n", json); // {"name":"Mash","star":4,"hits":[2,2,1,3]}
            break;
        }
        default:
            // Unknown scenario: report emptiness rather than leaving the
            // caller's outputs uninitialized.
            *body_content = NULL;
            *body_len = 0;
            return;
    } // end switch across request types

    *body_content = json;
    *body_len = strlen(json);

} // end json_serialize()


// Take in POST JSON data and return a prediction_t *, status returned in status param
static void *json_deserialize(const int scenario, const void *data, char **status, const size_t len)
{
    prediction_t *predictions = NULL;
    switch (scenario)
    {
        case SCENARIO_RECS:
        {
            // Read JSON and get root
            yyjson_doc *doc = yyjson_read(data, len, 0);
            yyjson_val *root = yyjson_doc_get_root(doc);

            // what is in data? recslist
            yyjson_val *recslist = yyjson_obj_get(root, "recslist");
            size_t idx, max;

            // Returns the number of key-value pairs in this object.
            // Returns 0 if input is not an object.
            const int num_recs = (int) yyjson_arr_size(recslist);

            yyjson_val *element;

            // malloc a continuous block for all the predictions
            predictions = malloc((unsigned) num_recs * sizeof(prediction_t));

            // We have an array of objects
            yyjson_arr_foreach(recslist, idx, max, element)
            {
                size_t idx2, max2;
                yyjson_val *key, *val;
                yyjson_obj_foreach(element, idx2, max2, key, val)
                {
                    // assign the key, value into our return structure
                    // there's a new prediction now, check the key.
                    const char *key_str = yyjson_get_str(key);
                    if (key_str[0] == 'b' || key_str[0] == 'B') // bmhid (elementid)
                    {
                        predictions[idx].elementid = (uint32_t) yyjson_get_uint(val);
                    } else if (key_str[0] == 'r' || key_str[0] == 'R') // recvalue (rating)
                    {
                        predictions[idx].rating = yyjson_get_int(val);
                    } else
                    {
                        // popularity
                        predictions[idx].rating_count = yyjson_get_int(val); // NOTE: overload
                    }
                } // end iterating over each part of prediction
            } // end iterating over each element in array

            // Get root["status"]
            yyjson_val *json_status = yyjson_obj_get(root, "status");
            *status = malloc(strlen(yyjson_get_str(json_status)) + 1);
            strcpy(*status, yyjson_get_str(json_status));

            // Free the doc
            yyjson_doc_free(doc);
            break;
        } // end case SCENARIO_RECS
        case SCENARIO_SINGLEREC:
        {
            // Read JSON and get root
            yyjson_doc *doc = yyjson_read(data, len, 0);
            yyjson_val *root = yyjson_doc_get_root(doc);

            // malloc a prediction to hold the result
            predictions = malloc(sizeof(prediction_t));
            yyjson_val *res = yyjson_obj_get(root, "result");
            predictions->rating = yyjson_get_int(res);

            // Get root["status"]
            yyjson_val *json_status = yyjson_obj_get(root, "status");
            *status = malloc(strlen(yyjson_get_str(json_status)) + 1);
            strcpy(*status, yyjson_get_str(json_status));

            // Free the doc
            yyjson_doc_free(doc);
            break;
        } // end case SCENARIO_SINGLEREC
        case SCENARIO_EVENT:
        {
            // Read JSON and get root
            yyjson_doc *doc = yyjson_read(data, len, 0);
            yyjson_val *root = yyjson_doc_get_root(doc);

            // malloc a status to hold the result
            // Get root["status"]
            yyjson_val *json_status = yyjson_obj_get(root, "status");
            *status = malloc(strlen(yyjson_get_str(json_status)) + 1);
            strcpy(*status, yyjson_get_str(json_status));

            // Free the doc
            yyjson_doc_free(doc);
            break;
        } // end case SCENARIO_EVENT
        default: return NULL;
    }
    return predictions;
} // end json_deserialize()


#ifdef USE_PROTOBUF
// Make the scenario file and send back the pb_fname to the caller.
static void protobuf_serialize(const int scenario, const void *data, char **body_content, size_t *body_len)
{
    void *buf; // Buffer to store serialized data
    switch (scenario)
    {
        case SCENARIO_RECS:
        {
            // Do some protobuf-based calling here (try writing the protobuf to a file)
            const recs_request_t *rr = data;

            Recs recs_out = RECS__INIT;
            recs_out.personid = rr->personid;
            recs_out.popularity = rr->popularity;

            // Finish constructing the protobuf message.
            *body_len = recs__get_packed_size(&recs_out); // This is calculated packing length
            buf = malloc(*body_len); // Allocate required serialized buffer length
            recs__pack(&recs_out, buf); // Pack the data
            break;
        }

        case SCENARIO_EVENT:
        {
            // Do some protobuf-based calling here (try writing the protobuf to a file)
            const event_t *er = data;

            Event event_out = EVENT__INIT;
            event_out.personid = er->personid;
            event_out.elementid = er->eltid;

            // Finish constructing the protobuf message.
            *body_len = event__get_packed_size(&event_out); // This is calculated packing length
            buf = malloc(*body_len); // Allocate required serialized buffer length
            event__pack(&event_out, buf); // Pack the data
            break;
        }

        case SCENARIO_SINGLEREC:
        {
            // Do some protobuf-based calling here (try writing the protobuf to a file)
            // The single rec request is just user/eltid which is in a rating_t
            const recs_request_t *rr = (const recs_request_t *) data;
            InternalSingleRec singlerec_out = INTERNAL_SINGLE_REC__INIT;
            singlerec_out.personid = (uint32_t) rr->personid;
            singlerec_out.elementid = (uint32_t) rr->ratings_list->elementid;

            // Finish constructing the protobuf message.
            *body_len = internal_single_rec__get_packed_size(&singlerec_out);
            buf = malloc(*body_len);
            internal_single_rec__pack(&singlerec_out, buf);
            break;
        }
        default: return;
    } // end switch across request types

    *body_content = buf;
    return;
} // end protobuf_serialize()


// Take in protobuf message in data, len of msg, and return prediction_t*, status string
static void *protobuf_deserialize(int scenario, const void *data, char **status, const size_t len)
{
    switch (scenario)
    {
        case SCENARIO_RECS:
        {
            // decode the message.
            RecsResponse *recs_response = recs_response__unpack(NULL, len, data);
            if (recs_response == NULL)
            {
                printf("ERROR: Decoding recs has just now failed. :( \n");
                recs_response__free_unpacked(recs_response, NULL);
                return NULL;
            }

            const size_t status_len = strlen(recs_response->status);
            assert(status_len > 0 && status_len < 1024);
            *status = malloc(status_len + 1);

            strcpy(*status, recs_response->status);

            // Print the data contained in the message.
            printf("recslist count is ---%d---\n", (int) recs_response->n_recslist);
            // printf("status from recs_response is ---%s---\n", recs_response->status);
            for (size_t i = 0; i < recs_response->n_recslist; i++)
            {
                printf("recslist at %zu element id is %d, rec value is %d, popularity is %d\n",
                       i,
                       recs_response->recslist[i]->elementid,
                       recs_response->recslist[i]->rating,
                       recs_response->recslist[i]->popularity);
            }
            recs_response__free_unpacked(recs_response, NULL);
            return NULL;
        }

        case SCENARIO_SINGLEREC:
        {
            // Now we are ready to decode the message.
            InternalSingleRecResponse *message_in2 = internal_single_rec_response__unpack(NULL, len, data);

            // Print the data contained in the message.
            // printf("status from internal single rec response is ---%s---\n", message_in2->status);
            assert(! strcmp(message_in2->status, "ok"));
            // the response has the rec value in the "result" line
            // load up the structure with the recs

            prediction_t *message_out = malloc(sizeof(prediction_t));
            message_out->rating = message_in2->result;

            // protobuf cleanup
            internal_single_rec_response__free_unpacked(message_in2, NULL);
            return message_out;
        }

        case SCENARIO_EVENT:
        {
            // Now we are ready to decode the message.
            EventResponse *message_in2 = event_response__unpack(NULL, len, data);

            const size_t status_len = strlen(message_in2->status);
            assert(status_len > 0 && status_len < 1024);
            *status = malloc(status_len + 1);
            strcpy(*status, message_in2->status);

             // protobuf cleanup
            event_response__free_unpacked(message_in2, NULL);
            return NULL;
        }

        default: return NULL;
    } // end switch across scenario
} // end protobuf_deserialize()
#endif

static protocol_interface json_protocol =
{
    .serialize = json_serialize,
    .deserialize = json_deserialize,
};

#ifdef USE_PROTOBUF
static protocol_interface protobuf_protocol =
{
    .serialize = protobuf_serialize,
    .deserialize = protobuf_deserialize,
};
#endif

#ifdef USE_PROTOBUF
static protocol_interface *protocol = &protobuf_protocol;
#else
static protocol_interface *protocol = &json_protocol;
#endif



// Provide a random integer in [0, limit)
unsigned int random_uint(unsigned int limit)
{
    union
    {
        unsigned int i;
        unsigned char c[sizeof(unsigned int)];
    } u;

    u.i = 0;

    do
    {
        if (!RAND_bytes(u.c, sizeof(u.c)))
        {
            printf("Can't get random bytes from openssl. Exiting.\n");
            exit(1);
        }
    } while (u.i < (-limit % limit)); /* u.i < (2**size % limit) */
    return u.i % limit;
} // end random_uint()


static int needle_compare(const void *a, const void *b)
{
    return (*(int*)a - *(int*)b);
} // end needle_compare()



// Test bemorehuman
void TestAccuracy(void)
{
    /*

     Plan:
     0) iterate over all users for whom we need to generate recs (for steps 1-6)
     1) get ratings
     2) (used to be: create new user but not needed atm)
     3) set aside some of the ratings for that user. We'll use these later for comparison
     4) call server with some /event calls to add some events, just to test /event call
     5) call bemorehuman server and populate MAX_PREDS... elt rec structure in mem with preds for that person
     6) compare what we set aside in 3) with what's in 5) and spit those results out
     7) collate & print results
     8) generate random preds to compare "random" with bemorehuman

     */

    size_t i;
    size_t userCounter = 0;
    long long start, finish, total_time = 0, total_time_needle = 0;

    // prepare to iterate over all users for whom we need to generate recs for (for steps 1-7)
    size_t numrows, num_held_back;
    unsigned int curelement_int;
    uint32_t userid;
    int currat, held_back[4096], elts_to_send[4096], rats_to_send[4096];
    int ratings[MAX_PREDS_PER_PERSON], num_found = 0, total_held_back = 0;
    double diff_total;

    double squared, sum_squares = 0.0, rmse = 0.0, xobs = 0.0, nrmse;
    int num_sum_squares = 0;

    // NOTE: no srand()/rand() here — all randomness comes from random_uint()
    // (OpenSSL). The old srand() call was dead code.
    unsigned int rand_rating;
    double random_avg = 0.0;
    // Begin loading ratings.
    // Create the big_rat.
    g_big_rat = (rating_t *) calloc(BE.num_ratings, sizeof(rating_t));

    if (g_big_rat == 0)
    {
        printf("FATAL ERROR: Out of memory when creating g_big_rat.\n");
        exit(-1);
    }
    // Create the big_rat_index
    g_big_rat_index = (uint32_t *) calloc(BE.num_people + 1, sizeof(uint32_t));
    if (g_big_rat_index == 0)
    {
        printf("FATAL ERROR: Out of memory when creating g_big_rat_index.\n");
        exit(-1);
    }

    // Begin fread-ing the 2 memory structures.

    // Read the big_rat
    char file_to_open[strlen(BE.working_dir) + strlen(RATINGS_BR_INDEX) + 2];

    strlcpy(file_to_open, BE.working_dir, sizeof(file_to_open));
    strlcat(file_to_open, "/", sizeof(file_to_open));
    strlcat(file_to_open, RATINGS_BR, sizeof(file_to_open));
    FILE *rat_out = fopen(file_to_open, "r");
    size_t num_ratings_read, num_indices_read;
    assert(NULL != rat_out);

    num_ratings_read = fread(g_big_rat, sizeof(rating_t), BE.num_ratings, rat_out);
    printf("Number of ratings read from bin file: %lu and we expected %" PRIu64 " to be read.\n",
           num_ratings_read, BE.num_ratings);
    fclose(rat_out);
    assert(num_ratings_read == BE.num_ratings);
    // end loading big_rat

    double floaty = 32.0 / (double) g_ratings_scale;
    int num1 = 0, num2 = 0, num3 = 0, num4 = 0, num5 = 0, num6 = 0, num7 = 0,
            num8 = 0, num9 = 0, num10 = 0;

    // Do we need to adjust the ratings based on a user-specified scale?
    if (g_ratings_scale != 32)
    {
        /*
        // test the ratings by outputting to test file
        char proto_fname[128];
        strcpy(proto_fname, FILE_TEMPLATE);
        const int fd = mkstemp(proto_fname);
        if (fd == -1)
        {
            perror("Error creating temporary file");
            exit(EXIT_FAILURE);
        }

        FILE *file = fdopen(fd, "w");
        if (!file)
        {
            perror("Error opening temporary ratings file for writing");
            exit(EXIT_FAILURE);
        }
        */
        for (i = 0; i < BE.num_ratings; i++)
        {
            // Ratings in bin file are always 32-based so need to convert to natural scale
            double floaty2 = (double) g_big_rat[i].rating / floaty;
            g_big_rat[i].rating = (short) bmh_round(floaty2);
            if (0 == g_big_rat[i].rating) g_big_rat[i].rating = 1;

            if (1 == g_big_rat[i].rating) num1++;
            else if (2 == g_big_rat[i].rating) num2++;
            else if (3 == g_big_rat[i].rating) num3++;
            else if (4 == g_big_rat[i].rating) num4++;
            else if (5 == g_big_rat[i].rating) num5++;
            else if (6 == g_big_rat[i].rating) num6++;
            else if (7 == g_big_rat[i].rating) num7++;
            else if (8 == g_big_rat[i].rating) num8++;
            else if (9 == g_big_rat[i].rating) num9++;
            else if (10 == g_big_rat[i].rating) num10++;
            /*
            // Write content to the temporary file
            // Make sure to use fwrite and not fprintff with %s
            char buf[64];
            sprintf(buf, "%d\t%d\t%d\n", g_big_rat[i].userid, g_big_rat[i].elementid, g_big_rat[i].rating);
            size_t len = strlen(buf);
            fwrite(buf, len, 1, file);
            */
        } // end for across all ratings
        /*
        // file cleanup
        fflush(file);
        fclose(file);
        */
    } // end if we're not in 32-scale

    // Read the big_rat_index
    strlcpy(file_to_open, BE.working_dir, sizeof(file_to_open));
    strlcat(file_to_open, "/", sizeof(file_to_open));
    strlcat(file_to_open, RATINGS_BR_INDEX, sizeof(file_to_open));
    rat_out = fopen(file_to_open, "r");
    assert(NULL != rat_out);

    num_indices_read = fread(g_big_rat_index, sizeof(uint32_t), BE.num_people + 1, rat_out);
    printf("Number of index locations read from bin file: %lu and we expected %" PRIu64 " to be read.\n",
           num_indices_read, BE.num_people + 1);
    fclose(rat_out);
    assert(num_indices_read == BE.num_people + 1);
    // end loading big_rat_index

    // begin loading of elements.out which is file of the form: elementid,elementname  (on each line)

    // Heap-allocated and zeroed (+ 1 b/c id's start at 1): a stack VLA of
    // this size overflows for datasets with ~1M elements, and zero-init means
    // elements missing from the file print as "(null)" instead of garbage
    // pointers fed to printf("%s").
    char **elements = (char **) calloc((size_t) BE.num_elts + 1, sizeof(char *));
    if (elements == NULL)
    {
        printf("FATAL ERROR: Out of memory when creating elements.\n");
        exit(-1);
    }

    // Read the elements file
    strlcpy(file_to_open, BE.working_dir, sizeof(file_to_open));
    strlcat(file_to_open, "/", sizeof(file_to_open));
    strlcat(file_to_open, "elements.out", sizeof(file_to_open));
    FILE *elts_file = fopen(file_to_open, "r");
    assert(NULL != elts_file);

    int eltid;

    // can also use strrchr instead of strtok
    char line[256];
    i = 1;
    while (fgets(line, sizeof(line), elts_file) != 0)
    {
        // errything before the ',' is the eltid
        // errything after the ',' is the band name
        char *token;
        char *search = ",\r\n";

        token = strtok(line, search);
        eltid = atoi(token);

        // Bounds-check: an eltid outside 1..num_elts would write past the
        // elements array.
        if (eltid < 1 || (uint64_t) eltid > BE.num_elts)
        {
            printf("WARNING: elements.out has eltid %d out of range 1-%" PRIu64 "; skipping line.\n",
                   eltid, BE.num_elts);
            i++;
            continue;
        }

        token = strtok(NULL, search);
        if (NULL != token)
        {
            const int len = strlen(token) + 1;
            elements[eltid] = (char *) calloc(len, 1);
            strlcat(elements[eltid], token, len);
        }
        else
            elements[eltid] = 0;
        //printf("i: %zu, eltid: %d, elements[eltid] is ---%s---\n", i, eltid, elements[eltid]);
        i++;
    } // end while fgets'ing lines from elements file

    fclose(elts_file);
    // end loading of elements.out which is file of the form: elementid,elementname  (on each line)

    // At this point we can use the g_big_rat to get ratings.
    //
    // Heap-allocated (VLAs of these sizes would overflow the stack for large
    // -n), and the -g group override is applied BEFORE sizing the arrays —
    // the old code sized userids[] by g_num_testing_people first and then
    // overwrote it with 4 under -g, writing past a zero-sized VLA when -g was
    // given without -n.
    if (g_group_test)
        g_num_testing_people = 4;

    int *userids = (int *) malloc(g_num_testing_people * sizeof(int));
    double *avg_diff = (double *) calloc(g_num_testing_people, sizeof(double));
    int *avg_diff_num_found = (int *) calloc(g_num_testing_people, sizeof(int));
    if (userids == NULL || avg_diff == NULL || avg_diff_num_found == NULL)
    {
        printf("FATAL ERROR: Out of memory when creating testing arrays.\n");
        exit(-1);
    }

    // Are we testing for a specific group of people?
    if (g_group_test)
    {
        userids[0] = 3071;
        userids[1] = 5218;
        userids[2] = 8099;
        userids[3] = 16986;
    } else // We're testing for a bunch of randos.
    {
        for (i = 0; i < g_num_testing_people; i++)
        {
            // [1, num_people]: userid 0 has no ratings (and its index entry
            // is never populated), so don't pick it.
            userids[i] = (int) (random_uint((unsigned int) BE.num_people) + 1);
        }
    }
    int *needle_timings = (int*)malloc(1 * sizeof(int)); // just setting this up for reallocs later

    // 0) iterate over the users
    for (; userCounter < g_num_testing_people; userCounter++)
    {
        userid = userids[userCounter];
        printf("userid is %u\n", userid);

        // Compute how much we have done and print it out.
        printf("*** %zu people were processed out of %zu for this run. ***\n", userCounter, g_num_testing_people);
        printf("*** %f percent of people have been processed for this run. ***\n",
               floor(100 * (double) userCounter / (double) g_num_testing_people));

        num_held_back = 0;

        // Find this user's segment in g_big_rat (sorted by userid, then
        // elementid) with binary searches instead of scanning all num_ratings
        // rows per user. A missing user yields an empty segment (start ==
        // end), which we skip below — the old code trusted
        // g_big_rat_index[userid] blindly, and entries for users absent from
        // the ratings file are uninitialized garbage in the exported index.
        uint64_t seg_start, seg_end;
        {
            uint64_t lo = 0, hi = num_ratings_read;
            while (lo < hi)   // lower bound: first row with userid >= target
            {
                uint64_t mid = lo + (hi - lo) / 2;
                if (g_big_rat[mid].userid < userid)
                    lo = mid + 1;
                else
                    hi = mid;
            }
            seg_start = lo;
            hi = num_ratings_read;
            while (lo < hi)   // upper bound: first row with userid > target
            {
                uint64_t mid = lo + (hi - lo) / 2;
                if (g_big_rat[mid].userid <= userid)
                    lo = mid + 1;
                else
                    hi = mid;
            }
            seg_end = lo;
        }
        numrows = seg_end - seg_start;

        if (numrows == 0)
        {
            printf("WARNING: userid %u has no ratings in big_rat (skipping).\n", userid);
            continue;
        }

        // Begin preparing recs request.
        size_t len;
        char *body, *raw_response = NULL;

        recs_request_t rr;
        // If protocol is protobuf, only need to send personid b/c recgen is aware of all ratings
        // If protocol is JSON, need to send ratings b/c recgen won't know who this is
        // and will need to send ratingslist array with elementid,rating.

        rr.personid = (uint32_t) userids[userCounter];
        rr.popularity = HIGHEST_POP_NUMBER;

        // For json, send errything we don't hold back. We'll need to send these later for the singlerec calls as well.

        // begin holding back some
        size_t send_counter = 0;

        // Iterate over the ratings for this user.
        // NOTE: old protobuf had a cap of 200
        const size_t starter = (size_t) seg_start;
	    for (i = 0; i < (numrows < 200 ? numrows : 200); i++)
        {
            curelement_int = g_big_rat[starter + i].elementid;
            currat = g_big_rat[starter + i].rating;

            // 3) set aside 33% of all ratings for that user. We'll use these later for comparison with the actual recs
            // Pick some to hold back. The 1 below is arbitrary.
            if (1 == (i % 3))
            {
                // store the currat for later
                ratings[num_held_back] = currat;
                held_back[num_held_back] = (int) curelement_int;
                num_held_back++;
                total_held_back++;
            }
	        else
            {
                // populate array with the elts to send
                elts_to_send[send_counter] = (signed) curelement_int;
                rats_to_send[send_counter] = currat;
                send_counter++;
            }
        }
        printf("num_held_back for this user is %zu\n", num_held_back);
        printf("num sent as ratings is %lu\n", send_counter);

        // allocate & populate stucture to send
        rating_item_t *ri = malloc((unsigned) send_counter * sizeof(rating_item_t));
        for (i = 0; i < send_counter; i++)
        {
            ri[i].elementid = (uint32_t) elts_to_send[i];
            ri[i].rating = rats_to_send[i];
        }
        rr.ratings_list = ri;
        rr.num_ratings = (int) send_counter;
        // end holding back some

        //
        // Scenario: recs
        //
        // Create the body content then we can then pass the body to contact_bemorehuman_server
        size_t body_length;
        protocol->serialize(SCENARIO_RECS, &rr, (char **) &body, &body_length);

        start = current_time_micros();

        // this is a send/receive part
        if (protocol == &json_protocol)
            len = contact_bemorehuman_server(PROTOCOL_JSON, SCENARIO_RECS, body, body_length, (char **) &raw_response);
        else
            len = contact_bemorehuman_server(PROTOCOL_PROTOBUF, SCENARIO_RECS, body, body_length, (char **) &raw_response);
        finish = current_time_micros();
        total_time += (finish - start);

        printf("Time to get recs for user %u with %zu ratings is %lld micros.\n", userid, numrows, finish - start);
        free(body);
        free(ri);

        if (0 == len)
        {
            printf("ERROR: length of response from recs call is 0. Check server logs.\n");
            exit(EXIT_FAILURE);
        }

        // this is a deserialize part
        char *status = NULL;
        // The recs scenario is timing-only — its predictions are unused, but
        // free what deserialize() allocated (the old code leaked all of it).
        prediction_t *recs_preds = (prediction_t *) protocol->deserialize(SCENARIO_RECS, raw_response, &status, len);
        free(recs_preds);
        free(raw_response);
        raw_response = NULL;
        free(status);
        status = NULL;

        //
        // Scenario: /event
        //
        // 4) call server with some /event calls to add some events, just to test /event call

        if (g_test_event_call == true)
        {
            // We want to call /event num_held_back times just to test things out. No particular reason for this number.
            for (i = 0; i < num_held_back; i++)
            {
                event_t er;
                er.eltid = (uint32_t) i + 1;
                er.personid = (uint32_t) userids[userCounter];

                protocol->serialize(SCENARIO_EVENT, &er, &body, &body_length);

                // call the server
                start = current_time_micros();
                if (protocol == &json_protocol)
                    len = contact_bemorehuman_server(PROTOCOL_JSON, SCENARIO_EVENT, body, body_length, (char **) &raw_response);
                else
                    len = contact_bemorehuman_server(PROTOCOL_PROTOBUF, SCENARIO_EVENT, body, body_length, (char **) &raw_response);

                finish = current_time_micros();
                printf("Time to send event for user %u with %zu ratings is %lld micros.\n", userid, numrows, finish - start);
                free(body);
                if (0 == len)
                {
                    printf("ERROR: length of response from event call is 0. Check server logs.\n");
                    exit(EXIT_FAILURE);
                }

                protocol->deserialize(SCENARIO_EVENT, raw_response, &status, len);
                free(raw_response);
                raw_response = NULL;

                // Must check for NULL
                if (NULL == status)
                {
                    printf("ERROR: deserialized status response from event call is NULL. Exiting.\n");
                    exit(-1);
                }

                // Print the data contained in the message.
                printf("status from event response is ---%s---\n", status);
                assert(! strcmp(status, "ok"));
                free(status);
                status = NULL;
            } // end for loop over num_held_back
        } // end if we want to test the /event call

        /*
         * Scenario: dynamic scan
         */

        // 5) call bemorehuman server and populate MAX_PREDS... elt rec structure in mem with preds for that person
        // Dynamic scan, similar to dynamic rate. It's scan b/c we're sending one id to the server and saying "what about this element?"
        // It's called Dynamic b/c it changes for each film for which we want to get the pred.

        int recval;
        num_found = 0;
        diff_total = 0.0;
        prediction_t *deserialized_data;

        // Save the timings so we can sort and get median. (Guard the realloc:
        // realloc(ptr, 0) may free and return NULL, which the old code
        // misreported as an out-of-memory error when the first user had no
        // held-back ratings.)
        if (total_held_back > 0)
        {
            void *tmp = (int*)realloc(needle_timings, total_held_back * sizeof(int));
            if (NULL == tmp)
            {
                free(needle_timings);
                needle_timings = NULL;
                printf("Can't realloc. Exiting.\n");
                exit (-1);
            }
            else
            {
                needle_timings = tmp;
            }
        }

        // One reusable request item for the whole needle loop (the serializer
        // copies what it needs into the body); the old code malloc'd one per
        // needle and never freed it.
        rating_item_t one_ri;

        // We need to call dynamic scan num_held_back times.
        for (i = 0; i < num_held_back; i++)
        {
            one_ri.elementid = (uint32_t) held_back[i];

            rr.personid = (uint32_t) userids[userCounter];
            rr.ratings_list = &one_ri;

            protocol->serialize(SCENARIO_SINGLEREC, &rr, (char **) &body, &body_length);

            start = current_time_micros();

            // call the server
            if (protocol == &json_protocol)
                len = contact_bemorehuman_server(PROTOCOL_JSON, SCENARIO_SINGLEREC, body, body_length, (char **) &raw_response);
            else
                len = contact_bemorehuman_server(PROTOCOL_PROTOBUF, SCENARIO_SINGLEREC, body, body_length, (char **) &raw_response);

            finish = current_time_micros();
            total_time_needle += (finish - start);
            needle_timings[i + total_held_back - num_held_back] = (finish - start);

            free(body);
            recval = 0;
            if (0 == len)
            {
                // Server hiccup: count this needle as "not found" rather than
                // deserializing a NULL response (the old code crashed here).
                printf("WARNING: length of response from singlerec call is 0 for elt %d; counting as not found.\n",
                       held_back[i]);
            }
            else
            {
                deserialized_data = (prediction_t *) protocol->deserialize(SCENARIO_SINGLEREC, raw_response, &status, len);

                // unpack deserialized_data to get the recval
                if (deserialized_data) recval = deserialized_data->rating;
                free(deserialized_data);
            }
            free(raw_response);
            raw_response = NULL;
            free(status);
            status = NULL;

            // Bounds-checked elt name; elements[] is zeroed, so a missing
            // name prints as "(null)" instead of dereferencing garbage.
            const char *elt_name = ((held_back[i] >= 1 && (size_t) held_back[i] <= BE.num_elts)
                                    ? elements[held_back[i]] : NULL);
            printf("For user %u holding back elt \"%-32s\", id %6d, rating %3d, recval %3d, delta %3d\n",
                   userid, elt_name ? elt_name : "(null)", held_back[i], ratings[i], recval, abs(recval - ratings[i]));

            // add an if check here to see if bemorehuman said anything about this one. 0 or -1 maybe? Dunno.
            if (recval > 0)
            {
                num_found++;
                diff_total += abs(ratings[i] - recval);

                // Make a random number
                rand_rating = random_uint((unsigned) g_ratings_scale) + 1;

                random_avg += abs(ratings[i] - (int) rand_rating);

                squared = pow((ratings[i] - recval), 2);
                sum_squares += squared;
                num_sum_squares++;

                // nrmse (also called coefficient of variation)
                xobs += ratings[i];
            }
        } // end for loop over num_held_back

        // 6) compare what we set aside in 3) with what's in 5) and spit those results out
        //     - "for this user we are on average 1.2 away for the 5's we held back (and store 1.2 for later)

        // what's the difference between num_5_found and num_held_back? this will tell us how many we found in the top max_preds_per_person
        printf("^^^ The diff btwn num_held_back and num_found is %zu - %d = %lu\n", num_held_back, num_found,
               num_held_back - (unsigned long) num_found);

        // print some summary info
        // (Check num_found BEFORE dividing — the old code divided first and
        // overwrote the resulting NaN with 999 afterwards.)
        if (num_found > 0)
        {
            avg_diff[userCounter] = diff_total / (double) num_found;
            avg_diff_num_found[userCounter] = num_found;
            printf("For the user %u we are on average %f away for the elts we held back\n", userid, avg_diff[userCounter]);
        }
        else
        {
            // no elts found: mark for exclusion from the averages below
            avg_diff[userCounter] = 999;
            avg_diff_num_found[userCounter] = 0;
        }
    } // end iterating over the users

    printf(
        "\nTotal time is %lld micros (%lld millis) to generate a total of %lu strongest recs, or %llu micros per rec.\n",
        total_time,
        total_time / 1000,
        20 * g_num_testing_people,
        (unsigned long long) bmh_round(((double) total_time) / (double) (20 * g_num_testing_people)));


    // 8) collate & print results
    // NOTE: don't mutate g_num_testing_people in this loop (the old code did,
    // which shrank the bound mid-iteration and skipped the remaining users,
    // leaving their avg_diff entries unvisited); count users-with-data
    // separately instead.
    double overall_avg = 0.0;
    int sum_num_found = 0;
    size_t users_with_data = 0;
    for (i = 0; i < g_num_testing_people; i++)
    {
        if (avg_diff[i] < 999)
        {
            // We need to not take simple average but rather the weighted average
            overall_avg += avg_diff[i] * avg_diff_num_found[i];
            sum_num_found += avg_diff_num_found[i];
            users_with_data++;
        }
        // else: bad data — no elts found for this person; excluded from the
        // averages below
    }


    // Sort needle_timings. total_held_back can be 0 (every tested user had
    // fewer than 2 ratings) — guard the median/average rather than dividing
    // by zero or reading needle_timings[0] of a zero-sized buffer.
    if (total_held_back > 0)
    {
        qsort(needle_timings, total_held_back, sizeof(int), needle_compare);

        // Now the midpoint is the median timing.
        printf("Median timing for needle-in-haystack recs used to determine MAE: %d micros.\n",
            needle_timings[total_held_back / 2]);

        // Show the average timing, too.
        int avg_time_per_needle = (int) (total_time_needle / (long long) total_held_back);
        printf("Average timing for needle-in-haystack recs used to determine MAE: %d micros.\n", avg_time_per_needle);
    }
    else
    {
        printf("No held-back ratings to time this run.\n");
    }

    // Now show some accuracy numbers.
    if (sum_num_found > 0)
    {
        overall_avg = overall_avg / (double) sum_num_found;

        printf(
            "\n**Across all %zu users we're evaluating, Mean Absolute Error (MAE) is %f, or %f percent for the ones we held back\n",
            users_with_data, overall_avg, (double) 100 * overall_avg / g_ratings_scale);
    }
    else
    {
        printf("\nNo predictions were found for any held-back elt; no MAE this run.\n");
    }

    // Random baseline: random_avg accumulates over the SAME held-back elts the
    // MAE covers (those with a prediction), so divide by that count — not by
    // total_held_back — or the baseline is unfairly deflated.
    if (sum_num_found > 0)
    {
        random_avg = random_avg / (double) sum_num_found;
        printf("Across all %zu users we're evaluating, random recs have MAE of %f.\n", users_with_data, random_avg);
    }


    // compute the rmse!
    if (0 != num_sum_squares)
    {
        rmse = sum_squares / num_sum_squares;
        rmse = sqrt(rmse);

        // compute the nrmse, normalized to the mean of the observed data
        xobs = xobs / num_sum_squares;
        nrmse = rmse / xobs;
    }
    else
    {
        rmse = 0.0;
        nrmse = 0.0;
    }

    printf("Overall RMSE for this run is %f\n", rmse);
    printf("Total held back: %d\n", total_held_back);
    printf("Num_found is: %d\n", sum_num_found);
    printf("Overall NRMSE for this run is %f\n", nrmse);
    printf("g_num_testing_people is: %zu\n\n", users_with_data);

    if (5 == g_ratings_scale)
        printf("num1 is %d, num2 is %d, num3 is %d, num4 is %d, num5 is %d\n", num1, num2, num3, num4, num5);
    else if (10 == g_ratings_scale)
        printf(
            "num1: %d, num2: %d, num3: %d, num4: %d, num5: %d, num6: %d, num7: %d, num8: %d, num9: %d, num10: %d\n",
            num1, num2, num3, num4, num5, num6, num7, num8, num9, num10);

    // clean up
    for (i = 1; i <= (size_t) BE.num_elts; i++)
        free(elements[i]);
    free(elements);
    free(userids);
    free(avg_diff);
    free(avg_diff_num_found);
    free(needle_timings);
    free(g_big_rat);
    g_big_rat = NULL;
    free(g_big_rat_index);
    g_big_rat_index = NULL;

    cleanup_http_client();
} // end testAccuracy()


int main(int argc, char **argv)
{
    // NOTE that this client, test-accuracy, is assumed to be invoked on dev, hitting against server process on dev (default)
    // or optionally on stage or production as below.

    // Load the config file.
    load_config_file();

#ifdef USE_PROTOBUF
    protocol = &protobuf_protocol;
    printf("*** Using protobuf data protocol instead of default JSON ***\n");
    syslog(LOG_INFO, "*** Setting test-accuracy to use protobuf instead of json to talk to the server.");
#endif
    // Use getopt to help manage the options on the command line.
    int opt;
    while ((opt = getopt(argc, argv, "egn:pr:s")) != -1)
    {
        switch (opt)
        {
            case 'e': // for "testing /event call"
                g_test_event_call = true;
                printf("*** Testing the /event call. NOTE: This will send random ratings to the server. ***\n");
                break;
            case 'g': // for "group test"
                g_group_test = true;
                printf("*** Testing specific hard-coded group... ***\n");
                break;

            case 'n': // for "number of users"
                if (strtol(optarg, NULL, 10) < 1)
                {
                    printf("Error: the argument for -n should be > 0 instead of %s. Exiting. ***\n", optarg);
                    exit(EXIT_FAILURE);
                }
                g_num_testing_people = (size_t) strtol(optarg, NULL, 10);
                printf("*** Starting test-accuracy with number of testing people: %zu ***\n", g_num_testing_people);
                break;
            case 'p': // for "prod"
                g_server_location = TEST_LOC_PROD;
                printf("*** Testing against prod... ***\n");
                break;
            case 'r': // -r N: ratings are on a 1..N scale; normalized
                      // internally to 32 buckets for comparison against the
                      // 32-bucket valence/rec machinery (see below).
                if (strtol(optarg, NULL, 10) < 2 || strtol(optarg, NULL, 10) > 32)
                {
                    printf("Error: the argument for -r should be > 1 and < 33 instead of %s. Exiting. ***\n", optarg);
                    exit(EXIT_FAILURE);
                }
                g_ratings_scale = (int) strtol(optarg, NULL, 10);
                printf("*** Starting test-accuracy: ratings are on a %d-bucket scale; normalized internally to 32 buckets ***\n", g_ratings_scale);
                break;
            case 's': // for "stage"
                g_server_location = TEST_LOC_STAGE;
                printf("*** Testing against stage... ***\n");
                break;

            default:
                printf("Don't understand. Check args. Need one or more of e, g, j, n, p, r, or s. \n");
                fprintf(stderr, "Usage: %s [-e | -g | -n num_testing_people | -p | -r inputscale | -s]\n",
                        argv[0]);
                exit(EXIT_FAILURE);
        } // end switch
    } // end while

    // -n and -g are both optional per the usage string, but with neither the
    // run has zero testing people and the summary math divides by zero. Fail
    // early with a clear message instead.
    if (!g_group_test && g_num_testing_people == 0)
    {
        printf("No testing people specified. Use -n <num_testing_people> or -g for the hard-coded group. Exiting. ***\n");
        exit(EXIT_FAILURE);
    }

    TestAccuracy();

    exit(EXIT_SUCCESS);
} // end main ()
