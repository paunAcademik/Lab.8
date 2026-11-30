#define _CRT_SECURE_NO_WARNINGS
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <inttypes.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define MAX_CARS 256
#define W_MAX 5
#define K_MAX 2
#define P_MAX 2

#define SHM_NAME    "Local\\PodV7_Shm"
#define MUTEX_NAME  "Local\\PodV7_Mutex"
#define CAR_SEM_FMT "Local\\PodV7_Car_%d"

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
    int64_t last_ts;
    LARGE_INTEGER start_qpc;
    LARGE_INTEGER qpc_freq;
    CarInfo cars[MAX_CARS];
} SharedState;

typedef struct {
    int dir;
    int weight;
    int arrival_ms;
    int cross_ms;
} CarSpec;

static int64_t get_timestamp_us(SharedState *shm) {
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    int64_t delta = (int64_t)(now.QuadPart - shm->start_qpc.QuadPart);
    int64_t ts = (delta * 1000000LL) / (int64_t)shm->qpc_freq.QuadPart;
    if (ts < shm->last_ts) {
        ts = shm->last_ts;
    }
    shm->last_ts = ts;
    return ts;
}

static void log_event(SharedState *shm, HANDLE log_handle, int idx, const char *event) {
    char buf[128];
    int64_t ts = get_timestamp_us(shm);
    int len = snprintf(buf, sizeof(buf), "%" PRId64 " %d %c %d NORM %s %d\n",
                       ts,
                       shm->cars[idx].id,
                       (shm->cars[idx].dir == DIR_N) ? 'N' : 'S',
                       shm->cars[idx].weight,
                       event,
                       shm->on_bridge_weight);
    if (len > 0) {
        DWORD written = 0;
        WriteFile(log_handle, buf, (DWORD)len, &written, NULL);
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

    /* Cazul A: podul este gol -> prioritate la sensul cu max_opp, apoi cea mai veche cerere */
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

    /* Cazul B: podul este ocupat -> pot intra doar masini din acelasi sens (regula a) */
    int d = shm->current_dir;
    int opp = 1 - d;

    if (wait_cnt[d] == 0) {
        return -1;
    }

    /* Regula f): blocam intrari noi daca o masina din sens opus a atins K */
    if (wait_cnt[opp] > 0 && max_opp[opp] >= K_MAX) {
        return -1;
    }

    /* Sortam masinile care asteapta in sensul curent dupa req_seq (FIFO) */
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

    /* Regulile b), e) si g) */
    for (int i = 0; i < count; i++) {
        int idx = waiting_list[i];
        const CarInfo *c = &shm->cars[idx];
        if (shm->on_bridge_weight + c->weight <= W_MAX) {
            return idx;
        }
        if (c->same_overtaken >= P_MAX) {
            return -1;
        }
    }

    return -1;
}

static void enter_bridge_locked(SharedState *shm, HANDLE log_handle, int idx) {
    CarInfo *c = &shm->cars[idx];
    c->state = STATE_ON_BRIDGE;
    shm->current_dir = c->dir;
    shm->on_bridge_count++;
    shm->on_bridge_weight += c->weight;

    for (int j = 0; j < shm->num_cars; j++) {
        if (shm->cars[j].state == STATE_WAITING) {
            if (shm->cars[j].dir != c->dir) {
                shm->cars[j].opp_entered++;
            } else if (c->req_seq > shm->cars[j].req_seq) {
                shm->cars[j].same_overtaken++;
            }
        }
    }

    log_event(shm, log_handle, idx, "ENTER");
}

static void signal_car(int idx) {
    char sem_name[64];
    snprintf(sem_name, sizeof(sem_name), CAR_SEM_FMT, idx);
    HANDLE h = OpenSemaphoreA(SEMAPHORE_MODIFY_STATE, FALSE, sem_name);
    if (h != NULL) {
        ReleaseSemaphore(h, 1, NULL);
        CloseHandle(h);
    }
}

static void pass_baton_or_unlock(SharedState *shm, HANDLE mutex) {
    int next = find_next_eligible_car(shm);
    if (next != -1) {
        signal_car(next);
    } else {
        ReleaseSemaphore(mutex, 1, NULL);
    }
}

static int run_car_child(int idx, int arrival_ms, int cross_ms, const char *log_path) {
    HANDLE hMap = OpenFileMappingA(FILE_MAP_ALL_ACCESS, FALSE, SHM_NAME);
    if (!hMap) {
        fprintf(stderr, "Child %d: OpenFileMappingA failed (%lu)\n", idx, GetLastError());
        return 1;
    }

    SharedState *shm = (SharedState *)MapViewOfFile(hMap, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(SharedState));
    if (!shm) {
        fprintf(stderr, "Child %d: MapViewOfFile failed (%lu)\n", idx, GetLastError());
        CloseHandle(hMap);
        return 1;
    }

    HANDLE mutex = OpenSemaphoreA(SYNCHRONIZE | SEMAPHORE_MODIFY_STATE, FALSE, MUTEX_NAME);
    char my_sem_name[64];
    snprintf(my_sem_name, sizeof(my_sem_name), CAR_SEM_FMT, idx);
    HANDLE my_sem = OpenSemaphoreA(SYNCHRONIZE | SEMAPHORE_MODIFY_STATE, FALSE, my_sem_name);

    HANDLE log_handle = CreateFileA(
        log_path,
        FILE_APPEND_DATA,
        FILE_SHARE_READ | FILE_SHARE_WRITE,
        NULL,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL,
        NULL
    );

    if (!mutex || !my_sem || log_handle == INVALID_HANDLE_VALUE) {
        fprintf(stderr, "Child %d: failed to open IPC/log handles (%lu)\n", idx, GetLastError());
        if (log_handle != INVALID_HANDLE_VALUE) CloseHandle(log_handle);
        if (my_sem) CloseHandle(my_sem);
        if (mutex) CloseHandle(mutex);
        UnmapViewOfFile(shm);
        CloseHandle(hMap);
        return 1;
    }

    if (arrival_ms > 0) {
        Sleep((DWORD)arrival_ms);
    }

    WaitForSingleObject(mutex, INFINITE);
    shm->cars[idx].req_seq = ++shm->next_seq;
    shm->cars[idx].opp_entered = 0;
    shm->cars[idx].same_overtaken = 0;
    shm->cars[idx].state = STATE_WAITING;
    log_event(shm, log_handle, idx, "REQ");

    int next = find_next_eligible_car(shm);
    if (next == idx) {
        enter_bridge_locked(shm, log_handle, idx);
        pass_baton_or_unlock(shm, mutex);
    } else {
        if (next != -1) {
            signal_car(next);
        } else {
            ReleaseSemaphore(mutex, 1, NULL);
        }

        /* Asteptare fara busy-waiting; la trezire procesul detine deja batonul */
        WaitForSingleObject(my_sem, INFINITE);
        enter_bridge_locked(shm, log_handle, idx);
        pass_baton_or_unlock(shm, mutex);
    }

    /* Traversarea podului (timp finit, regula c) */
    Sleep((DWORD)cross_ms);

    WaitForSingleObject(mutex, INFINITE);
    shm->on_bridge_count--;
    shm->on_bridge_weight -= shm->cars[idx].weight;
    if (shm->on_bridge_count == 0) {
        shm->current_dir = DIR_NONE;
    }
    shm->cars[idx].state = STATE_DONE;
    log_event(shm, log_handle, idx, "EXIT");

    pass_baton_or_unlock(shm, mutex);

    CloseHandle(log_handle);
    CloseHandle(my_sem);
    CloseHandle(mutex);
    UnmapViewOfFile(shm);
    CloseHandle(hMap);
    return 0;
}

int main(int argc, char **argv) {
    /* Mod proces-copil (masina) */
    if (argc == 6 && strcmp(argv[1], "--car") == 0) {
        int idx = atoi(argv[2]);
        int arrival_ms = atoi(argv[3]);
        int cross_ms = atoi(argv[4]);
        const char *log_path = argv[5];
        return run_car_child(idx, arrival_ms, cross_ms, log_path);
    }

    /* Mod proces-parinte */
    int num_cars = 60;
    const char *log_path = "bridge_windows.log";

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

    srand((unsigned int)time(NULL) ^ (unsigned int)GetCurrentProcessId());

    CarSpec specs[MAX_CARS];
    int cumulative_ms = 0;
    for (int i = 0; i < num_cars; i++) {
        specs[i].dir = rand() % 2;
        specs[i].weight = 1 + (rand() % 3);
        cumulative_ms += 15 + (rand() % 18); /* 15..32 ms intre sosiri */
        specs[i].arrival_ms = cumulative_ms;
        specs[i].cross_ms = 20 + (rand() % 25); /* 20..44 ms traversare */
    }

    /* Creare / golire fisier de log inainte de lansarea copiilor */
    HANDLE init_log = CreateFileA(
        log_path,
        GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE,
        NULL,
        CREATE_ALWAYS,
        FILE_ATTRIBUTE_NORMAL,
        NULL
    );
    if (init_log == INVALID_HANDLE_VALUE) {
        fprintf(stderr, "CreateFileA log failed (%lu)\n", GetLastError());
        return 1;
    }
    CloseHandle(init_log);

    /* Memorie partajata cu nume (CreateFileMappingA) */
    HANDLE hMap = CreateFileMappingA(
        INVALID_HANDLE_VALUE,
        NULL,
        PAGE_READWRITE,
        0,
        (DWORD)sizeof(SharedState),
        SHM_NAME
    );
    if (!hMap) {
        fprintf(stderr, "CreateFileMappingA failed (%lu)\n", GetLastError());
        return 1;
    }

    SharedState *shm = (SharedState *)MapViewOfFile(hMap, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(SharedState));
    if (!shm) {
        fprintf(stderr, "MapViewOfFile failed (%lu)\n", GetLastError());
        CloseHandle(hMap);
        return 1;
    }

    memset(shm, 0, sizeof(SharedState));
    shm->num_cars = num_cars;
    shm->current_dir = DIR_NONE;
    QueryPerformanceFrequency(&shm->qpc_freq);
    QueryPerformanceCounter(&shm->start_qpc);

    for (int i = 0; i < num_cars; i++) {
        shm->cars[i].id = i + 1;
        shm->cars[i].dir = specs[i].dir;
        shm->cars[i].weight = specs[i].weight;
        shm->cars[i].state = STATE_INIT;
    }

    /* Semafoare cu nume (CreateSemaphoreA) */
    HANDLE mutex = CreateSemaphoreA(NULL, 1, 1, MUTEX_NAME);
    if (!mutex) {
        fprintf(stderr, "CreateSemaphoreA mutex failed (%lu)\n", GetLastError());
        UnmapViewOfFile(shm);
        CloseHandle(hMap);
        return 1;
    }

    HANDLE car_sems[MAX_CARS];
    for (int i = 0; i < num_cars; i++) {
        char sem_name[64];
        snprintf(sem_name, sizeof(sem_name), CAR_SEM_FMT, i);
        car_sems[i] = CreateSemaphoreA(NULL, 0, 1, sem_name);
        if (!car_sems[i]) {
            fprintf(stderr, "CreateSemaphoreA car %d failed (%lu)\n", i, GetLastError());
            return 1;
        }
    }

    /* Lansare procese-copil cu CreateProcessA */
    char exe_path[MAX_PATH];
    if (GetModuleFileNameA(NULL, exe_path, MAX_PATH) == 0) {
        fprintf(stderr, "GetModuleFileNameA failed (%lu)\n", GetLastError());
        return 1;
    }

    HANDLE proc_handles[MAX_CARS];
    for (int i = 0; i < num_cars; i++) {
        char cmd[1024];
        snprintf(cmd, sizeof(cmd), "\"%s\" --car %d %d %d \"%s\"",
                 exe_path, i, specs[i].arrival_ms, specs[i].cross_ms, log_path);

        STARTUPINFOA si;
        PROCESS_INFORMATION pi;
        ZeroMemory(&si, sizeof(si));
        ZeroMemory(&pi, sizeof(pi));
        si.cb = sizeof(si);

        if (!CreateProcessA(NULL, cmd, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi)) {
            fprintf(stderr, "CreateProcessA failed for car %d (%lu)\n", i, GetLastError());
            return 1;
        }
        CloseHandle(pi.hThread);
        proc_handles[i] = pi.hProcess;
    }

    /* Asteptare terminare toate procesele (suporta si >64 procese) */
    for (int i = 0; i < num_cars; i++) {
        WaitForSingleObject(proc_handles[i], INFINITE);
        CloseHandle(proc_handles[i]);
    }

    for (int i = 0; i < num_cars; i++) {
        CloseHandle(car_sems[i]);
    }
    CloseHandle(mutex);
    UnmapViewOfFile(shm);
    CloseHandle(hMap);

    printf("Final Windows simulation (%d cars) finished. Log saved to %s\n",
           num_cars, log_path);
    return 0;
}