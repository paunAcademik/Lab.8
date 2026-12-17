#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <semaphore.h>
#include <time.h>

#define MAX_GREUTATE 5   /* W = 5 (regula b) */
#define MAX_OPUS     2   /* K = 2 (regula f) */
#define MAX_ACELASI  2   /* P = 2 (regula g) */
#define MAX_MASINI   256

#define SHM_NAME "/podul_shm_var67"
#define MTX_NAME "/podul_mtx_var67"

typedef struct {
    int id;
    char sens;
    int greutate;
    int depasiri_opus;
    int depasiri_acelasi;
} Cerere;

typedef struct {
    int greutate_pod;
    int nr_pe_pod;
    char sens_pod;
    struct timespec timp_start;
    int nr_asteapta;
    int coada[MAX_MASINI];          /* indecsii masinilor care asteapta */
    Cerere cereri[MAX_MASINI];
} StarePartajata;

static StarePartajata *stare = NULL;
static sem_t *lacat = NULL;
static char nume_log[256] = "podul.log";

static void dormi_ms(int ms) {
    struct timespec ts = { ms / 1000, (ms % 1000) * 1000000L };
    nanosleep(&ts, NULL);
}

static long timp_us(void) {
    struct timespec acum;
    clock_gettime(CLOCK_MONOTONIC, &acum);
    return (acum.tv_sec - stare->timp_start.tv_sec) * 1000000L +
           (acum.tv_nsec - stare->timp_start.tv_nsec) / 1000L;
}

static void scrie_log(int id, char sens, int greutate, const char *ev) {
    FILE *f = fopen(nume_log, "a");
    if (f) {
        fprintf(f, "%ld %d %c %d NORM %s %d\n",
                timp_us(), id, sens, greutate, ev, stare->greutate_pod);
        fclose(f);
    }
}

static void nume_sem_masina(int id, char *buf, size_t sz) {
    snprintf(buf, sz, "/podul_go_%d", id);
}

/* Verifica regulile a), b), f) si g) pentru masina de pe pozitia `poz` din coada */
static int este_permis(int poz) {
    int idx = stare->coada[poz];
    Cerere *m = &stare->cereri[idx];

    if (stare->nr_pe_pod > 0 && stare->sens_pod != m->sens)
        return 0;
    if (stare->greutate_pod + m->greutate > MAX_GREUTATE)
        return 0;

    for (int i = 0; i < poz; i++) {
        Cerere *veche = &stare->cereri[stare->coada[i]];
        if (veche->sens == m->sens) {
            if (veche->depasiri_acelasi >= MAX_ACELASI)
                return 0;
        } else {
            if (veche->depasiri_opus >= MAX_OPUS)
                return 0;
        }
    }
    return 1;
}

static void actualizeaza_coada(void) {
    int i = 0;
    while (i < stare->nr_asteapta) {
        if (este_permis(i)) {
            int idx = stare->coada[i];
            Cerere *m = &stare->cereri[idx];

            for (int j = 0; j < i; j++) {
                Cerere *veche = &stare->cereri[stare->coada[j]];
                if (veche->sens == m->sens)
                    veche->depasiri_acelasi++;
                else
                    veche->depasiri_opus++;
            }

            for (int j = i; j < stare->nr_asteapta - 1; j++)
                stare->coada[j] = stare->coada[j + 1];
            stare->nr_asteapta--;

            stare->sens_pod = m->sens;
            stare->nr_pe_pod++;
            stare->greutate_pod += m->greutate;
            scrie_log(m->id, m->sens, m->greutate, "ENTER");

            char sname[64];
            nume_sem_masina(m->id, sname, sizeof(sname));
            sem_t *go = sem_open(sname, 0);
            if (go != SEM_FAILED) {
                sem_post(go);
                sem_close(go);
            }
        } else {
            i++;
        }
    }
}

static void proces_masina(int idx, int id, char sens, int greutate, int trav_ms) {
    char sname[64];
    nume_sem_masina(id, sname, sizeof(sname));
    sem_t *go = sem_open(sname, 0);

    /* 1. REQ */
    sem_wait(lacat);
    stare->cereri[idx].id = id;
    stare->cereri[idx].sens = sens;
    stare->cereri[idx].greutate = greutate;
    stare->cereri[idx].depasiri_opus = 0;
    stare->cereri[idx].depasiri_acelasi = 0;
    stare->coada[stare->nr_asteapta++] = idx;
    scrie_log(id, sens, greutate, "REQ");
    actualizeaza_coada();
    sem_post(lacat);

    /* Asteptare blocanta */
    sem_wait(go);

    /* 2. Traversare */
    dormi_ms(trav_ms);

    /* 3. EXIT */
    sem_wait(lacat);
    stare->nr_pe_pod--;
    stare->greutate_pod -= greutate;
    scrie_log(id, sens, greutate, "EXIT");
    actualizeaza_coada();
    sem_post(lacat);

    sem_close(go);
    _exit(0);
}

int main(int argc, char **argv) {
    int n = 60;
    unsigned seed = (unsigned)time(NULL);
    int mod = 0; /* 0=aleator, 1=scenariu1, 2=scenariu2 */

    if (argc > 1 && strcmp(argv[1], "scenariu1") == 0) {
        mod = 1; n = 21;
        if (argc > 2) strncpy(nume_log, argv[2], sizeof(nume_log) - 1);
    } else if (argc > 1 && strcmp(argv[1], "scenariu2") == 0) {
        mod = 2; n = 21;
        if (argc > 2) strncpy(nume_log, argv[2], sizeof(nume_log) - 1);
    } else {
        if (argc > 1) n = atoi(argv[1]);
        if (argc > 2) seed = (unsigned)strtoul(argv[2], NULL, 10);
        if (argc > 3) strncpy(nume_log, argv[3], sizeof(nume_log) - 1);
    }
    if (n > MAX_MASINI) n = MAX_MASINI;

    FILE *f = fopen(nume_log, "w");
    if (!f) { perror("fopen"); return 1; }
    fclose(f);

    /* Curatare resurse ramase de la o rulare anterioara */
    shm_unlink(SHM_NAME);
    sem_unlink(MTX_NAME);
    for (int i = 1; i <= n; i++) {
        char sname[64];
        nume_sem_masina(i, sname, sizeof(sname));
        sem_unlink(sname);
    }

    int fd = shm_open(SHM_NAME, O_CREAT | O_RDWR, 0666);
    ftruncate(fd, sizeof(StarePartajata));
    stare = mmap(NULL, sizeof(StarePartajata), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    memset(stare, 0, sizeof(StarePartajata));
    clock_gettime(CLOCK_MONOTONIC, &stare->timp_start);

    lacat = sem_open(MTX_NAME, O_CREAT | O_EXCL, 0666, 1);

    srand(seed);
    for (int i = 0; i < n; i++) {
        int id = i + 1;
        char sens;
        int greutate, sosire_ms, trav_ms;

        if (mod == 1) {
            sens = (i == 1) ? 'S' : 'N';
            greutate = 1; sosire_ms = (i == 1) ? 5 : 10; trav_ms = 35;
        } else if (mod == 2) {
            sens = 'N';
            greutate = (i == 3) ? 3 : 1; sosire_ms = (i == 3) ? 5 : 10; trav_ms = 35;
        } else {
            sens = (rand() % 2) ? 'N' : 'S';
            greutate = 1 + rand() % 3;
            sosire_ms = rand() % 6;
            trav_ms = 5 + rand() % 26;
        }

        char sname[64];
        nume_sem_masina(id, sname, sizeof(sname));
        sem_t *go = sem_open(sname, O_CREAT | O_EXCL, 0666, 0);
        sem_close(go);

        dormi_ms(sosire_ms);
        pid_t pid = fork();
        if (pid == 0) {
            proces_masina(i, id, sens, greutate, trav_ms);
        }
    }

    for (int i = 0; i < n; i++)
        wait(NULL);

    sem_close(lacat);
    sem_unlink(MTX_NAME);
    for (int i = 1; i <= n; i++) {
        char sname[64];
        nume_sem_masina(i, sname, sizeof(sname));
        sem_unlink(sname);
    }
    munmap(stare, sizeof(StarePartajata));
    close(fd);
    shm_unlink(SHM_NAME);

    printf("Gata. Log salvat in %s\n", nume_log);
    return 0;
}
