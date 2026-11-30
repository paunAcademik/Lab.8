#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_ID 1024
#define W_MAX 5
#define K_MAX 2
#define P_MAX 2

typedef struct {
    int seen;
    int dir;            /* 0 = N, 1 = S */
    int weight;
    int stage;          /* 0=none, 1=REQ, 2=ENTER, 3=EXIT */
    int req_line;
    int opp_entered;
    int same_overtaken;
} TrackCar;

int main(int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr, "Usage: %s <log_file>\n", argv[0]);
        return 1;
    }

    FILE *f = fopen(argv[1], "r");
    if (!f) {
        perror("fopen");
        return 1;
    }

    TrackCar cars[MAX_ID];
    memset(cars, 0, sizeof(cars));

    long long ts, prev_ts = -1;
    int id, weight, logged_bw;
    char dir_c, type[16], event[16];
    int line_no = 0;

    int on_bridge_cnt = 0;
    int on_bridge_weight = 0;
    int current_dir = -1;

    int errors = 0;
    int max_weight_seen = 0;
    int max_opp_seen = 0;
    int max_same_seen = 0;
    int total_cars = 0;

    char line[256];
    while (fgets(line, sizeof(line), f)) {
        line_no++;
        if (sscanf(line, "%lld %d %c %d %15s %15s %d",
                   &ts, &id, &dir_c, &weight, type, event, &logged_bw) != 7) {
            printf("[ERR line %d] Invalid format: %s", line_no, line);
            errors++;
            continue;
        }
        if (ts < prev_ts) {
            printf("[ERR line %d] Non-monotonic timestamp: %lld < %lld\n", line_no, ts, prev_ts);
            errors++;
        }
        prev_ts = ts;

        if (id < 1 || id >= MAX_ID || (dir_c != 'N' && dir_c != 'S') ||
            weight < 1 || weight > 3 || strcmp(type, "NORM") != 0) {
            printf("[ERR line %d] Invalid field values\n", line_no);
            errors++;
            continue;
        }

        int d = (dir_c == 'N') ? 0 : 1;
        TrackCar *c = &cars[id];

        if (strcmp(event, "REQ") == 0) {
            if (c->seen) {
                printf("[ERR line %d] Duplicate REQ for car %d\n", line_no, id);
                errors++;
            }
            c->seen = 1;
            c->dir = d;
            c->weight = weight;
            c->stage = 1;
            c->req_line = line_no;
            total_cars++;

            if (logged_bw != on_bridge_weight) {
                printf("[ERR line %d] REQ bridge_weight=%d expected %d\n",
                       line_no, logged_bw, on_bridge_weight);
                errors++;
            }
        } else if (strcmp(event, "ENTER") == 0) {
            if (!c->seen || c->stage != 1 || c->dir != d || c->weight != weight) {
                printf("[ERR line %d] Invalid ENTER state for car %d\n", line_no, id);
                errors++;
            }
            if (on_bridge_cnt > 0 && current_dir != d) {
                printf("[ERR line %d] Rule a) violated! Car %d (%c) entered opposite dir\n",
                       line_no, id, dir_c);
                errors++;
            }
            if (on_bridge_weight + weight > W_MAX) {
                printf("[ERR line %d] Rule b) violated! Weight %d > %d\n",
                       line_no, on_bridge_weight + weight, W_MAX);
                errors++;
            }
            if (c->opp_entered > max_opp_seen) max_opp_seen = c->opp_entered;
            if (c->same_overtaken > max_same_seen) max_same_seen = c->same_overtaken;

            if (c->opp_entered > K_MAX) {
                printf("[ERR line %d] Rule f) violated! Car %d had %d opposite entries (> %d)\n",
                       line_no, id, c->opp_entered, K_MAX);
                errors++;
            }
            if (c->same_overtaken > P_MAX) {
                printf("[ERR line %d] Rule g) violated! Car %d overtaken %d times (> %d)\n",
                       line_no, id, c->same_overtaken, P_MAX);
                errors++;
            }

            c->stage = 2;
            on_bridge_cnt++;
            on_bridge_weight += weight;
            current_dir = d;
            if (on_bridge_weight > max_weight_seen) max_weight_seen = on_bridge_weight;

            if (logged_bw != on_bridge_weight) {
                printf("[ERR line %d] ENTER bridge_weight=%d expected %d\n",
                       line_no, logged_bw, on_bridge_weight);
                errors++;
            }

            /* Update counters for remaining waiting cars */
            for (int j = 1; j < MAX_ID; j++) {
                if (cars[j].seen && cars[j].stage == 1) {
                    if (cars[j].dir != d) {
                        cars[j].opp_entered++;
                    } else if (c->req_line > cars[j].req_line) {
                        cars[j].same_overtaken++;
                    }
                }
            }
        } else if (strcmp(event, "EXIT") == 0) {
            if (!c->seen || c->stage != 2) {
                printf("[ERR line %d] Invalid EXIT for car %d\n", line_no, id);
                errors++;
            }
            c->stage = 3;
            on_bridge_cnt--;
            on_bridge_weight -= weight;
            if (on_bridge_cnt == 0) current_dir = -1;

            if (logged_bw != on_bridge_weight) {
                printf("[ERR line %d] EXIT bridge_weight=%d expected %d\n",
                       line_no, logged_bw, on_bridge_weight);
                errors++;
            }
        } else {
            printf("[ERR line %d] Unknown event '%s'\n", line_no, event);
            errors++;
        }
    }
    fclose(f);

    for (int j = 1; j < MAX_ID; j++) {
        if (cars[j].seen && cars[j].stage != 3) {
            printf("[ERR] Car %d did not complete REQ->ENTER->EXIT (stage=%d)\n",
                   j, cars[j].stage);
            errors++;
        }
    }

    printf("Cars checked: %d | Max weight: %d/%d | Max opp_entered: %d/%d | Max same_overtaken: %d/%d\n",
           total_cars, max_weight_seen, W_MAX, max_opp_seen, K_MAX, max_same_seen, P_MAX);
    printf("Result: %s (%d errors)\n", (errors == 0) ? "PASS" : "FAIL", errors);
    return (errors == 0) ? 0 : 1;
}
