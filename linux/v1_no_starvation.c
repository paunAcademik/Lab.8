#define _DEFAULT_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <semaphore.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define MAX_CARS 128
#define W_MAX 5

#define SHM_NAME "/pod_v1_shm_7"
#define MUTEX_NAME "/pod_v1_mutex_7"
#define CAR_SEM_FMT "/pod_v1_car_7_%d"

enum { DIR_NONE = -1, DIR_N = 0, DIR_S = 1 };
enum { STATE_INIT = 0, STATE_WAITING = 1, STATE_ON_BRIDGE = 2, STATE_DONE = 3 };

typedef struct {
    int id;
    int dir;
    int weight;
    int req_seq;
    int state;
} CarInfo;

typedef struct {
    int num_cars;
    int on_bridge_count;
    int on_bridge_weight;
    int current_dir;
    int next_seq;
    long long last_ts;
    struct timespec start_time;
    CarInfo cars[MAX_CARS];
} SharedState;

typedef struct {
    int dir;
    int weight;
    int arrival_ms;
    int cross_ms;
} CarSpec;

static long long get_timestamp_us(SharedState *shm) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    long long ts = (now.tv_sec - shm->start_time.tv_sec) * 1000000LL +
                   (now.tv_nsec - shm->start_time.tv_nsec) / 1000LL;
    if (ts < shm->last_ts) {
        ts = shm->last_ts;
    }
    shm->last_ts = ts;
    return ts;
}

static void log_event(SharedState *shm, int log_fd, int idx, const char *event) {
    char buf[128];
    long long ts = get_timestamp_us(shm);
    int len = snprintf(buf, sizeof(buf), "%lld %d %c %d NORM %s %d\n",
                       ts,
                       shm->cars[idx].id,
                       (shm->cars[idx].dir == DIR_N) ? 'N' : 'S',
                       shm->cars[idx].weight,
                       event,
                       shm->on_bridge_weight);
    if (len > 0) {
        ssize_t ignored = write(log_fd, buf, (size_t)len);
        (void)ignored;
    }
}

/* Fara protectie la infometare: respecta doar a), b) si e) */
static int find_next_eligible_v1(const SharedState *shm) {
    int best = -1;

    if (shm->on_bridge_count == 0) {
        int best_seq = INT_MAX;
        for (int i = 0; i < shm->num_cars; i++) {
            if (shm->cars[i].state == STATE_WAITING && shm->cars[i].req_seq < best_seq) {
                best_seq = shm->cars[i].req_seq;
                best = i;
            }
        }
        return best;
    }

    int d = shm->current_dir;
    int best_seq = INT_MAX;
    for (int i = 0; i < shm->num_cars; i++) {
        const CarInfo *c = &shm->cars[i];
        if (c->state == STATE_WAITING &&
            c->dir == d &&
            shm->on_bridge_weight + c->weight <= W_MAX) {
            if (c->req_seq < best_seq) {
                best_seq = c->req_seq;
                best = i;
            }
        }
    }
    return best;
}

static void enter_bridge_locked(SharedState *shm, int log_fd, int idx) {
    shm->cars[idx].state = STATE_ON_BRIDGE;
    shm->current_dir = shm->cars[idx].dir;
    shm->on_bridge_count++;
    shm->on_bridge_weight += shm->cars[idx].weight;
    log_event(shm, log_fd, idx, "ENTER");
}

static void car_process(int idx, SharedState *shm, sem_t *mutex,
                        sem_t **car_sems, int log_fd,
                        int arrival_ms, int cross_ms) {
    if (arrival_ms > 0) {
        usleep((useconds_t)arrival_ms * 1000U);
    }

    sem_wait(mutex);
    shm->cars[idx].req_seq = ++shm->next_seq;
    shm->cars[idx].state = STATE_WAITING;
    log_event(shm, log_fd, idx, "REQ");

    int next = find_next_eligible_v1(shm);
    if (next == idx) {
        enter_bridge_locked(shm, log_fd, idx);
        int another = find_next_eligible_v1(shm);
        if (another != -1) {
            sem_post(car_sems[another]);
        } else {
            sem_post(mutex);
        }
    } else {
        if (next != -1) {
            sem_post(car_sems[next]);
        } else {
            sem_post(mutex);
        }

        sem_wait(car_sems[idx]);
        enter_bridge_locked(shm, log_fd, idx);
        int another = find_next_eligible_v1(shm);
        if (another != -1) {
            sem_post(car_sems[another]);
        } else {
            sem_post(mutex);
        }
    }

    usleep((useconds_t)cross_ms * 1000U);

    sem_wait(mutex);
    shm->on_bridge_count--;
    shm->on_bridge_weight -= shm->cars[idx].weight;
    if (shm->on_bridge_count == 0) {
        shm->current_dir = DIR_NONE;
    }
    shm->cars[idx].state = STATE_DONE;
    log_event(shm, log_fd, idx, "EXIT");

    int after = find_next_eligible_v1(shm);
    if (after != -1) {
        sem_post(car_sems[after]);
    } else {
        sem_post(mutex);
    }

    _exit(0);
}

int main(int argc, char **argv) {
    if (argc < 3) {
        fprintf(stderr, "Usage: %s <opp|heavy> <log_file>\n", argv[0]);
        return 1;
    }

    const char *mode = argv[1];
    const char *log_path = argv[2];
    CarSpec specs[MAX_CARS];
    int n = 0;

    if (strcmp(mode, "opp") == 0) {
        /* Scenariul 1: masina S (id 2) asteapta in timp ce 8 masini N intra inaintea ei */
        specs[n++] = (CarSpec){DIR_N, 2, 0, 90};
        specs[n++] = (CarSpec){DIR_S, 2, 15, 30};
        for (int i = 0; i < 8; i++) {
            specs[n++] = (CarSpec){DIR_N, 1, 25 + i * 20, 60};
        }
    } else if (strcmp(mode, "heavy") == 0) {
        /* Scenariul 2: masina grea N (id 2, 3t) depasita de 7 masini usoare N (1t) */
        specs[n++] = (CarSpec){DIR_N, 3, 0, 220};
        specs[n++] = (CarSpec){DIR_N, 3, 10, 30};
        for (int i = 0; i < 7; i++) {
            specs[n++] = (CarSpec){DIR_N, 1, 25 + i * 25, 35};
        }
    } else {
        fprintf(stderr, "Invalid mode '%s'. Use 'opp' or 'heavy'.\n", mode);
        return 1;
    }

    shm_unlink(SHM_NAME);
    sem_unlink(MUTEX_NAME);
    for (int i = 0; i < n; i++) {
        char name[64];
        snprintf(name, sizeof(name), CAR_SEM_FMT, i);
        sem_unlink(name);
    }

    int shm_fd = shm_open(SHM_NAME, O_CREAT | O_RDWR, 0644);
    if (shm_fd < 0) {
        perror("shm_open");
        return 1;
    }
    if (ftruncate(shm_fd, sizeof(SharedState)) < 0) {
        perror("ftruncate");
        return 1;
    }

    SharedState *shm = mmap(NULL, sizeof(SharedState), PROT_READ | PROT_WRITE,
                            MAP_SHARED, shm_fd, 0);
    if (shm == MAP_FAILED) {
        perror("mmap");
        return 1;
    }
    memset(shm, 0, sizeof(SharedState));
    shm->num_cars = n;
    shm->current_dir = DIR_NONE;
    clock_gettime(CLOCK_MONOTONIC, &shm->start_time);

    for (int i = 0; i < n; i++) {
        shm->cars[i].id = i + 1;
        shm->cars[i].dir = specs[i].dir;
        shm->cars[i].weight = specs[i].weight;
        shm->cars[i].state = STATE_INIT;
    }

    sem_t *mutex = sem_open(MUTEX_NAME, O_CREAT | O_EXCL, 0644, 1);
    if (mutex == SEM_FAILED) {
        perror("sem_open mutex");
        return 1;
    }

    sem_t *car_sems[MAX_CARS];
    for (int i = 0; i < n; i++) {
        char name[64];
        snprintf(name, sizeof(name), CAR_SEM_FMT, i);
        car_sems[i] = sem_open(name, O_CREAT | O_EXCL, 0644, 0);
        if (car_sems[i] == SEM_FAILED) {
            perror("sem_open car");
            return 1;
        }
    }

    int log_fd = open(log_path, O_WRONLY | O_CREAT | O_TRUNC | O_APPEND, 0644);
    if (log_fd < 0) {
        perror("open log");
        return 1;
    }

    pid_t pids[MAX_CARS];
    for (int i = 0; i < n; i++) {
        pid_t pid = fork();
        if (pid < 0) {
            perror("fork");
            return 1;
        }
        if (pid == 0) {
            car_process(i, shm, mutex, car_sems, log_fd,
                        specs[i].arrival_ms, specs[i].cross_ms);
        }
        pids[i] = pid;
    }

    for (int i = 0; i < n; i++) {
        waitpid(pids[i], NULL, 0);
    }

    close(log_fd);
    for (int i = 0; i < n; i++) {
        char name[64];
        snprintf(name, sizeof(name), CAR_SEM_FMT, i);
        sem_close(car_sems[i]);
        sem_unlink(name);
    }
    sem_close(mutex);
    sem_unlink(MUTEX_NAME);
    munmap(shm, sizeof(SharedState));
    close(shm_fd);
    shm_unlink(SHM_NAME);

    printf("V1 (%s) finished. Log saved to %s\n", mode, log_path);
    return 0;
}
