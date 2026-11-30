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

#define MAX_CARS 256
#define W_MAX 5
#define K_MAX 2
#define P_MAX 2

#define SHM_NAME "/pod_v7_shm"
#define MUTEX_NAME "/pod_v7_mutex"
#define CAR_SEM_FMT "/pod_v7_car_%d"

enum { DIR_NONE = -1, DIR_N = 0, DIR_S = 1 };
enum { STATE_INIT = 0, STATE_WAITING = 1, STATE_ON_BRIDGE = 2, STATE_DONE = 3 };

typedef struct {
    int id;
    int dir;             /* 0 = N, 1 = S */
    int weight;          /* 1..3 */
    int req_seq;         /* ordinea cererilor REQ */
    int opp_entered;     /* cate masini din sens opus au intrat dupa REQ */
    int same_overtaken;  /* cate masini din acelasi sens sosite ulterior au intrat inainte */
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
    int arrival_us;
    int cross_us;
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

static int find_next_eligible_car(const SharedState *shm) {
    int wait_cnt[2] = {0, 0};
    int max_opp[2] = {-1, -1};
    int min_seq[2] = {INT_MAX, INT_MAX};
    int oldest_idx[2] = {-1, -1};

    for (int i = 0; i < shm->num_cars; i++) {
        const CarInfo *c = &shm->cars[i];
        if (c->state == STATE_WAITING) {
            int d = c->dir;
            wait_cnt[d]++;
            if (c->opp_entered > max_opp[d]) {
                max_opp[d] = c->opp_entered;
            }
            if (c->req_seq < min_seq[d]) {
                min_seq[d] = c->req_seq;
                oldest_idx[d] = i;
            }
        }
    }

    if (wait_cnt[DIR_N] == 0 && wait_cnt[DIR_S] == 0) {
        return -1;
    }

    /* Cazul A: podul este gol -> alegem sensul cu prioritate maxima si cea mai veche masina */
    if (shm->on_bridge_count == 0) {
        int chosen_dir;
        if (wait_cnt[DIR_N] == 0) {
            chosen_dir = DIR_S;
        } else if (wait_cnt[DIR_S] == 0) {
            chosen_dir = DIR_N;
        } else if (max_opp[DIR_N] != max_opp[DIR_S]) {
            chosen_dir = (max_opp[DIR_N] > max_opp[DIR_S]) ? DIR_N : DIR_S;
        } else {
            chosen_dir = (min_seq[DIR_N] < min_seq[DIR_S]) ? DIR_N : DIR_S;
        }
        return oldest_idx[chosen_dir];
    }

    /* Cazul B: podul este ocupat -> pot intra doar masini in acelasi sens (regula a) */
    int d = shm->current_dir;
    int opp = 1 - d;

    if (wait_cnt[d] == 0) {
        return -1;
    }

    /* Regula f): nu mai lasam sensul curent sa intre daca o masina din sens opus a atins K */
    if (wait_cnt[opp] > 0 && max_opp[opp] >= K_MAX) {
        return -1;
    }

    /* Colectam masinile care asteapta in sensul curent si le sortam dupa req_seq */
    int waiting_list[MAX_CARS];
    int count = 0;
    for (int i = 0; i < shm->num_cars; i++) {
        if (shm->cars[i].state == STATE_WAITING && shm->cars[i].dir == d) {
            waiting_list[count++] = i;
        }
    }
    for (int i = 1; i < count; i++) {
        int key = waiting_list[i];
        int j = i - 1;
        while (j >= 0 && shm->cars[waiting_list[j]].req_seq > shm->cars[key].req_seq) {
            waiting_list[j + 1] = waiting_list[j];
            j--;
        }
        waiting_list[j + 1] = key;
    }

    /* Regulile b), e) si g): parcurgem in ordine FIFO */
    for (int i = 0; i < count; i++) {
        int idx = waiting_list[i];
        const CarInfo *c = &shm->cars[idx];
        if (shm->on_bridge_weight + c->weight <= W_MAX) {
            return idx;
        }
        /* Daca aceasta masina mai grea a fost deja depasita de P ori, blocam depasirile */
        if (c->same_overtaken >= P_MAX) {
            return -1;
        }
    }

    return -1;
}

static void enter_bridge_locked(SharedState *shm, int log_fd, int idx) {
    CarInfo *c = &shm->cars[idx];
    c->state = STATE_ON_BRIDGE;
    shm->current_dir = c->dir;
    shm->on_bridge_count++;
    shm->on_bridge_weight += c->weight;

    /* Actualizam contoarele pentru toate masinile care inca asteapta */
    for (int j = 0; j < shm->num_cars; j++) {
        if (shm->cars[j].state == STATE_WAITING) {
            if (shm->cars[j].dir != c->dir) {
                shm->cars[j].opp_entered++;
            } else if (c->req_seq > shm->cars[j].req_seq) {
                shm->cars[j].same_overtaken++;
            }
        }
    }

    log_event(shm, log_fd, idx, "ENTER");
}

static void pass_baton_or_unlock(SharedState *shm, sem_t *mutex, sem_t **car_sems) {
    int next = find_next_eligible_car(shm);
    if (next != -1) {
        sem_post(car_sems[next]);
    } else {
        sem_post(mutex);
    }
}

static void car_process(int idx, SharedState *shm, sem_t *mutex,
                        sem_t **car_sems, int log_fd,
                        int arrival_us, int cross_us) {
    if (arrival_us > 0) {
        usleep((useconds_t)arrival_us);
    }

    sem_wait(mutex);
    shm->cars[idx].req_seq = ++shm->next_seq;
    shm->cars[idx].opp_entered = 0;
    shm->cars[idx].same_overtaken = 0;
    shm->cars[idx].state = STATE_WAITING;
    log_event(shm, log_fd, idx, "REQ");

    int next = find_next_eligible_car(shm);
    if (next == idx) {
        enter_bridge_locked(shm, log_fd, idx);
        pass_baton_or_unlock(shm, mutex, car_sems);
    } else {
        if (next != -1) {
            sem_post(car_sems[next]);
        } else {
            sem_post(mutex);
        }

        /* Asteptare fara busy-waiting; la trezire procesul detine deja mutex-ul (baton) */
        sem_wait(car_sems[idx]);
        enter_bridge_locked(shm, log_fd, idx);
        pass_baton_or_unlock(shm, mutex, car_sems);
    }

    /* Traversarea podului dureaza un timp finit (regula c) */
    usleep((useconds_t)cross_us);

    sem_wait(mutex);
    shm->on_bridge_count--;
    shm->on_bridge_weight -= shm->cars[idx].weight;
    if (shm->on_bridge_count == 0) {
        shm->current_dir = DIR_NONE;
    }
    shm->cars[idx].state = STATE_DONE;
    log_event(shm, log_fd, idx, "EXIT");

    pass_baton_or_unlock(shm, mutex, car_sems);
    _exit(0);
}

int main(int argc, char **argv) {
    int num_cars = 60;
    const char *log_path = "bridge_linux.log";

    if (argc >= 2) {
        num_cars = atoi(argv[1]);
        if (num_cars < 1 || num_cars > MAX_CARS) {
            fprintf(stderr, "num_cars must be between 1 and %d\n", MAX_CARS);
            return 1;
        }
    }
    if (argc >= 3) {
        log_path = argv[2];
    }

    srand((unsigned int)time(NULL) ^ (unsigned int)getpid());

    CarSpec specs[MAX_CARS];
    int cumulative_us = 0;
    for (int i = 0; i < num_cars; i++) {
        specs[i].dir = rand() % 2;
        specs[i].weight = 1 + (rand() % 3);
        cumulative_us += (12 + rand() % 18) * 1000; /* 12..29 ms intre sosiri */
        specs[i].arrival_us = cumulative_us;
        specs[i].cross_us = (20 + rand() % 25) * 1000; /* 20..44 ms traversare */
    }

    /* Curatare preventiva */
    shm_unlink(SHM_NAME);
    sem_unlink(MUTEX_NAME);
    for (int i = 0; i < num_cars; i++) {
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
    shm->num_cars = num_cars;
    shm->current_dir = DIR_NONE;
    clock_gettime(CLOCK_MONOTONIC, &shm->start_time);

    for (int i = 0; i < num_cars; i++) {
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
    for (int i = 0; i < num_cars; i++) {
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
    for (int i = 0; i < num_cars; i++) {
        pid_t pid = fork();
        if (pid < 0) {
            perror("fork");
            return 1;
        }
        if (pid == 0) {
            car_process(i, shm, mutex, car_sems, log_fd,
                        specs[i].arrival_us, specs[i].cross_us);
        }
        pids[i] = pid;
    }

    for (int i = 0; i < num_cars; i++) {
        waitpid(pids[i], NULL, 0);
    }

    close(log_fd);
    for (int i = 0; i < num_cars; i++) {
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

    printf("Final Linux simulation (%d cars) finished. Log saved to %s\n",
           num_cars, log_path);
    return 0;
}
