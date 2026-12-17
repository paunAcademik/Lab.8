/*
 * Tema SO - Podul cu greutate limitata (Linux)
 * Varianta: W = 5, K = 2, P = 2 (fara ambulante -> mereu NORM)
 * Sincronizare: procese (fork), memorie partajata (shm_open/mmap)
 *               si semafoare POSIX cu nume (sem_open).
 *
 * Compilare: gcc -Wall -O2 -pthread v2_final_linux.c -o v2_final_linux -lrt
 * Rulare:    ./v2_final_linux [nr_masini] [seed] [fisier_log]
 *            ./v2_final_linux scenariu1 [fisier_log]
 *            ./v2_final_linux scenariu2 [fisier_log]
 *
 * IDEEA DE BAZA ("passing the baton" / predarea stafetei):
 *  - Starea comuna a podului si coada de asteptare stau in memorie partajata.
 *  - Semaforul binar `lacat` (val. initiala 1) protejeaza starea si scrierea in log.
 *  - Fiecare masina are un semafor privat `/podul_go_<id>` (val. initiala 0) pe care
 *    doarme blocant (fara busy-waiting) pana primeste dreptul de intrare.
 *  - Decizia de admitere se ia intr-un singur loc: actualizeaza_coada(), cu `lacat` luat.
 */

#define _POSIX_C_SOURCE 200809L  /* activeaza functiile POSIX moderne: clock_gettime, nanosleep */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>      /* fork, ftruncate, close, _exit */
#include <fcntl.h>       /* flag-uri O_CREAT, O_RDWR, O_EXCL */
#include <sys/mman.h>    /* shm_open, shm_unlink, mmap, munmap */
#include <sys/wait.h>    /* wait */
#include <semaphore.h>   /* sem_open, sem_wait, sem_post, sem_close, sem_unlink */
#include <time.h>        /* clock_gettime, nanosleep, time */

/* ==================== 1. CONSTANTE SI NUME IPC ==================== */
#define MAX_GREUTATE 5   /* W = 5 tone maxim pe pod simultan (regula b) */
#define MAX_OPUS     2   /* K = 2 masini max. din sens opus care pot depasi una care asteapta (regula f) */
#define MAX_ACELASI  2   /* P = 2 masini max. din acelasi sens venite dupa ea care o pot depasi (regula g) */
#define MAX_MASINI   256 /* capacitatea statica a vectorilor din memoria partajata */

/* Numele obiectelor IPC POSIX trebuie sa inceapa cu '/' (sunt create in /dev/shm) */
#define SHM_NAME "/podul_shm_var67"
#define MTX_NAME "/podul_mtx_var67"

/* ==================== 2. STRUCTURI DE DATE ==================== */

/* Datele unei cereri de traversare */
typedef struct {
    int id;                /* identificator unic (1..n), afisat in log */
    char sens;             /* 'N' (nord->sud) sau 'S' (sud->nord) */
    int greutate;          /* greutatea masinii: 1..3 tone */
    int depasiri_opus;     /* cate masini din sens opus, venite DUPA ea, au intrat inaintea ei */
    int depasiri_acelasi;  /* cate masini din acelasi sens, venite DUPA ea, au intrat inaintea ei */
} Cerere;

/*
 * Toata starea comuna accesata de procesele-copil.
 * `coada[]` retine INDECSI (0..n-1) in `cereri[]`, NU pointeri, pentru ca
 * in procese diferite acelasi segment mmap poate avea adrese virtuale diferite.
 */
typedef struct {
    int greutate_pod;               /* suma greutatilor masinilor aflate acum pe pod */
    int nr_pe_pod;                  /* cate masini se afla acum pe pod */
    char sens_pod;                  /* sensul curent de pe pod (conteaza doar cand nr_pe_pod > 0) */
    struct timespec timp_start;     /* referinta de timp comuna (t = 0) pentru toate procesele */
    int nr_asteapta;                /* numarul curent de masini aflate in coada */
    int coada[MAX_MASINI];          /* indecsii masinilor care asteapta, in ordinea stricta a REQ */
    Cerere cereri[MAX_MASINI];      /* vectorul cu toate cererile (indexat dupa `idx` al copilului) */
} StarePartajata;

/* Variabile globale mostenite de copii la fork() */
static StarePartajata *stare = NULL;      /* pointer spre segmentul de memorie partajata */
static sem_t *lacat = NULL;               /* semafor binar cu nume folosit ca mutex */
static char nume_log[256] = "podul.log";  /* calea fisierului de log (doar citita de copii) */

/* ==================== 3. FUNCTII AJUTATOARE ==================== */

/* Pauza blocanta in milisecunde (nu consuma CPU, nu e busy-waiting) */
static void dormi_ms(int ms) {
    struct timespec ts = { ms / 1000, (ms % 1000) * 1000000L };
    nanosleep(&ts, NULL);
}

/* Timpul scurs in microsecunde de la `timp_start` (CLOCK_MONOTONIC nu sare inapoi) */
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

/* Construieste numele semaforului privat al masinii cu `id` dat */
static void nume_sem_masina(int id, char *buf, size_t sz) {
    snprintf(buf, sz, "/podul_go_%d", id);
}

/* ==================== 4. LOGICA DE PLANIFICARE (SUB `lacat`) ==================== */

/*
 * Verifica daca masina aflata pe pozitia `poz` in coada poate intra pe pod ACUM.
 * Se apeleaza NUMAI cu `lacat` luat.
 */
static int este_permis(int poz) {
    int idx = stare->coada[poz];
    Cerere *m = &stare->cereri[idx];

    /* Regula a): nu intram daca pe pod sunt masini din sens opus */
    if (stare->nr_pe_pod > 0 && stare->sens_pod != m->sens)
        return 0;

    /* Regula b): nu depasim greutatea maxima W = 5 tone */
    if (stare->greutate_pod + m->greutate > MAX_GREUTATE)
        return 0;

    /*
     * Regulile f) si g): verificam TOATE masinile mai vechi din coada (0 .. poz-1).
     * Daca vreuna si-a epuizat limita de depasiri (P=2 acelasi sens / K=2 sens opus),
     * masina curenta nu are voie sa o depaseasca.
     * Prima masina (poz == 0) nu are pe nimeni in fata -> nu e blocata niciodata
     * de f) sau g), deci nu apar nici deadlock, nici infometare.
     */
    for (int i = 0; i < poz; i++) {
        Cerere *veche = &stare->cereri[stare->coada[i]];
        if (veche->sens == m->sens) {
            if (veche->depasiri_acelasi >= MAX_ACELASI)  /* regula g */
                return 0;
        } else {
            if (veche->depasiri_opus >= MAX_OPUS)        /* regula f */
                return 0;
        }
    }
    return 1;
}

/*
 * Parcurge coada de la cea mai veche masina la cea mai noua si lasa sa intre
 * toate masinile eligibile (se apeleaza NUMAI cu `lacat` luat).
 *
 * O singura trecere e suficienta: admiterea unei masini doar incarca podul si
 * creste contoarele de depasiri, deci o masina respinsa mai devreme in aceeasi
 * trecere nu poate deveni eligibila ulterior.
 */
static void actualizeaza_coada(void) {
    int i = 0;
    while (i < stare->nr_asteapta) {
        if (este_permis(i)) {
            int idx = stare->coada[i];
            Cerere *m = &stare->cereri[idx];

            /* Incrementam contoarele pentru toate masinile mai vechi depasite de `m` */
            for (int j = 0; j < i; j++) {
                Cerere *veche = &stare->cereri[stare->coada[j]];
                if (veche->sens == m->sens)
                    veche->depasiri_acelasi++;
                else
                    veche->depasiri_opus++;
            }

            /* Scoatem masina din coada mutand elementele din dreapta cu o pozitie la stanga */
            for (int j = i; j < stare->nr_asteapta - 1; j++)
                stare->coada[j] = stare->coada[j + 1];
            stare->nr_asteapta--;

            /* Predarea stafetei: actualizam starea podului si scriem ENTER INAINTE de trezire */
            stare->sens_pod = m->sens;
            stare->nr_pe_pod++;
            stare->greutate_pod += m->greutate;
            scrie_log(m->id, m->sens, m->greutate, "ENTER");

            /* Trezim procesul-masina prin semaforul sau privat (fara O_CREAT, exista deja) */
            char sname[64];
            nume_sem_masina(m->id, sname, sizeof(sname));
            sem_t *go = sem_open(sname, 0);
            if (go != SEM_FAILED) {
                sem_post(go);    /* semaforul trece din 0 in 1 (nu se pierde semnalul) */
                sem_close(go);   /* eliberam descriptorul local ca sa nu facem leak */
            }
            /* Nu incrementam `i`, deoarece pe pozitia `i` a venit urmatoarea masina */
        } else {
            i++;
        }
    }
}

/* ==================== 5. COMPORTAMENTUL UNUI PROCES-MASINA ==================== */

static void proces_masina(int idx, int id, char sens, int greutate, int trav_ms) {
    /* Deschidem semaforul privat creat in main() cu valoarea initiala 0 */
    char sname[64];
    nume_sem_masina(id, sname, sizeof(sname));
    sem_t *go = sem_open(sname, 0);

    /* ---- Faza 1: Cererea de acces (REQ) ---- */
    sem_wait(lacat);                               /* intram in sectiunea critica */
    stare->cereri[idx].id = id;
    stare->cereri[idx].sens = sens;
    stare->cereri[idx].greutate = greutate;
    stare->cereri[idx].depasiri_opus = 0;
    stare->cereri[idx].depasiri_acelasi = 0;
    stare->coada[stare->nr_asteapta++] = idx;      /* adaugam la final (ordinea cererii) */
    scrie_log(id, sens, greutate, "REQ");
    actualizeaza_coada();                          /* poate intra chiar acum, daca e loc */
    sem_post(lacat);                               /* iesim din sectiunea critica */

    /* ---- Faza 2: Asteptare blocanta (fara busy-waiting) ----
       Daca a fost deja admisa mai sus, `go` e 1 -> scade la 0 si trece imediat.
       Altfel, procesul doarme in kernel (0% CPU) pana ii da alt proces sem_post. */
    sem_wait(go);

    /* ---- Faza 3: Traversarea podului ----
       Se executa FARA `lacat`, ca sa poata fi mai multe masini simultan pe pod. */
    dormi_ms(trav_ms);

    /* ---- Faza 4: Iesirea de pe pod (EXIT) ---- */
    sem_wait(lacat);
    stare->nr_pe_pod--;
    stare->greutate_pod -= greutate;
    scrie_log(id, sens, greutate, "EXIT");
    actualizeaza_coada();                          /* eliberat loc -> verificam coada */
    sem_post(lacat);

    sem_close(go);
    /* _exit(0) termina imediat copilul fara sa goleasca bufferele stdio ale parintelui
       si garanteaza ca nu revine in bucla fork() din main() */
    _exit(0);
}

/* ==================== 6. PROGRAMUL PRINCIPAL (PARINTELE) ==================== */

int main(int argc, char **argv) {
    int n = 60;                         /* implicit 60 masini (>= 50 cerut de tema) */
    unsigned seed = (unsigned)time(NULL);
    int mod = 0;                        /* 0 = aleator, 1 = scenariu1, 2 = scenariu2 */

    /* Parsarea argumentelor din linia de comanda */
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

    /* Cream / golim fisierul de log inainte de lansarea copiilor */
    FILE *f = fopen(nume_log, "w");
    if (!f) { perror("fopen"); return 1; }
    fclose(f);

    /* Curatare preventiva: stergem obiectele ramase in /dev/shm de la o rulare intrerupta */
    shm_unlink(SHM_NAME);
    sem_unlink(MTX_NAME);
    for (int i = 1; i <= n; i++) {
        char sname[64];
        nume_sem_masina(i, sname, sizeof(sname));
        sem_unlink(sname);
    }

    /* Cream si mapam segmentul de memorie partajata (MAP_SHARED e obligatoriu intre procese) */
    int fd = shm_open(SHM_NAME, O_CREAT | O_RDWR, 0666);
    ftruncate(fd, sizeof(StarePartajata));
    stare = mmap(NULL, sizeof(StarePartajata), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    memset(stare, 0, sizeof(StarePartajata));
    clock_gettime(CLOCK_MONOTONIC, &stare->timp_start);  /* stabilim momentul t = 0 */

    /* Cream semaforul binar mutex (O_EXCL garanteaza ca nu refolosim unul vechi) */
    lacat = sem_open(MTX_NAME, O_CREAT | O_EXCL, 0666, 1);

    /* Lansarea celor `n` procese-masina */
    srand(seed);
    for (int i = 0; i < n; i++) {
        int id = i + 1;
        char sens;
        int greutate, sosire_ms, trav_ms;

        if (mod == 1) {
            /* Scenariu 1: sir de masini N (1 t) + o masina S venita a doua (id = 2) */
            sens = (i == 1) ? 'S' : 'N';
            greutate = 1; sosire_ms = (i == 1) ? 5 : 10; trav_ms = 35;
        } else if (mod == 2) {
            /* Scenariu 2: masini N usoare (1 t) + o masina N grea (3 t, id = 4) */
            sens = 'N';
            greutate = (i == 3) ? 3 : 1; sosire_ms = (i == 3) ? 5 : 10; trav_ms = 35;
        } else {
            /* Mod aleator: sens N/S, greutate 1..3 t, sosiri decalate 0..5 ms, traversare 5..30 ms */
            sens = (rand() % 2) ? 'N' : 'S';
            greutate = 1 + rand() % 3;
            sosire_ms = rand() % 6;
            trav_ms = 5 + rand() % 26;
        }

        /* Cream semaforul privat cu valoare 0 INAINTE de fork(), ca sa existe garantat
           daca alt proces incearca sa trezeasca masina imediat dupa REQ */
        char sname[64];
        nume_sem_masina(id, sname, sizeof(sname));
        sem_t *go = sem_open(sname, O_CREAT | O_EXCL, 0666, 0);
        sem_close(go);

        dormi_ms(sosire_ms);     /* decalaj intre sosiri */
        pid_t pid = fork();
        if (pid == 0) {
            proces_masina(i, id, sens, greutate, trav_ms);
        }
    }

    /* Asteptam terminarea tuturor copiilor (previne procesele zombie) */
    for (int i = 0; i < n; i++)
        wait(NULL);

    /* Curatenia finala: inchidem referintele si stergem numele din /dev/shm */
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
