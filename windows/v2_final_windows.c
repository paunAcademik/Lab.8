#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifdef _MSC_VER
#pragma comment(lib, "winmm.lib")
#endif

#define MAX_GREUTATE 5   /* W = 5 (regula b) */
#define MAX_OPUS     2   /* K = 2 (regula f) */
#define MAX_ACELASI  2   /* P = 2 (regula g) */
#define MAX_MASINI   256

#define SHM_NAME "Local\\PodulShm_var67"
#define MTX_NAME "Local\\PodulMtx_var67"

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
    LARGE_INTEGER timp_start;
    LARGE_INTEGER frecventa;
    int nr_asteapta;
    int coada[MAX_MASINI];          /* indecsii masinilor care asteapta */
    Cerere cereri[MAX_MASINI];
} StarePartajata;

static StarePartajata *stare = NULL;
static HANDLE lacat = NULL;
static char nume_log[256] = "podul_windows.log";

static void dormi_ms(int ms) {
    Sleep((DWORD)ms);
}

static long long timp_us(void) {
    LARGE_INTEGER acum;
    QueryPerformanceCounter(&acum);
    return (acum.QuadPart - stare->timp_start.QuadPart) * 1000000LL / stare->frecventa.QuadPart;
}

static void scrie_log(int id, char sens, int greutate, const char *ev) {
    FILE *f = fopen(nume_log, "ab");
    if (f) {
        fprintf(f, "%lld %d %c %d NORM %s %d\n",
                timp_us(), id, sens, greutate, ev, stare->greutate_pod);
        fclose(f);
    }
}

static void nume_sem_masina(int id, char *buf, size_t sz) {
    snprintf(buf, sz, "Local\\PodulGo_%d", id);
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
            HANDLE go = OpenSemaphoreA(SEMAPHORE_MODIFY_STATE, FALSE, sname);
            if (go) {
                ReleaseSemaphore(go, 1, NULL);
                CloseHandle(go);
            }
        } else {
            i++;
        }
    }
}

static int ruleaza_copil(int idx, int id, char sens, int greutate, int trav_ms, const char *log_path) {
    snprintf(nume_log, sizeof(nume_log), "%s", log_path);
    timeBeginPeriod(1);

    HANDLE hMap = OpenFileMappingA(FILE_MAP_ALL_ACCESS, FALSE, SHM_NAME);
    if (!hMap) {
        fprintf(stderr, "OpenFileMappingA esuat (cod %lu)\n", GetLastError());
        timeEndPeriod(1);
        return 1;
    }

    stare = (StarePartajata *)MapViewOfFile(hMap, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(StarePartajata));
    lacat = OpenSemaphoreA(SYNCHRONIZE | SEMAPHORE_MODIFY_STATE, FALSE, MTX_NAME);

    char sname[64];
    nume_sem_masina(id, sname, sizeof(sname));
    HANDLE go = OpenSemaphoreA(SYNCHRONIZE, FALSE, sname);

    if (!stare || !lacat || !go) {
        fprintf(stderr, "Nu pot deschide resursele partajate pentru masina %d\n", id);
        if (go) CloseHandle(go);
        if (lacat) CloseHandle(lacat);
        if (stare) UnmapViewOfFile(stare);
        CloseHandle(hMap);
        timeEndPeriod(1);
        return 1;
    }

    /* 1. Cererea de intrare (REQ) */
    WaitForSingleObject(lacat, INFINITE);
    stare->cereri[idx].id = id;
    stare->cereri[idx].sens = sens;
    stare->cereri[idx].greutate = greutate;
    stare->cereri[idx].depasiri_opus = 0;
    stare->cereri[idx].depasiri_acelasi = 0;
    stare->coada[stare->nr_asteapta++] = idx;
    scrie_log(id, sens, greutate, "REQ");
    actualizeaza_coada();
    ReleaseSemaphore(lacat, 1, NULL);

    /* Asteptare blocanta (fara busy-waiting) */
    WaitForSingleObject(go, INFINITE);

    /* 2. Traversarea podului */
    dormi_ms(trav_ms);

    /* 3. Iesirea de pe pod (EXIT) */
    WaitForSingleObject(lacat, INFINITE);
    stare->nr_pe_pod--;
    stare->greutate_pod -= greutate;
    scrie_log(id, sens, greutate, "EXIT");
    actualizeaza_coada();
    ReleaseSemaphore(lacat, 1, NULL);

    CloseHandle(go);
    CloseHandle(lacat);
    UnmapViewOfFile(stare);
    CloseHandle(hMap);
    timeEndPeriod(1);
    return 0;
}

int main(int argc, char **argv) {
    /* Mod intern: proces-copil (o masina) */
    if (argc >= 8 && strcmp(argv[1], "--copil") == 0) {
        return ruleaza_copil(
            atoi(argv[2]),          /* idx */
            atoi(argv[3]),          /* id */
            argv[4][0],             /* sens */
            atoi(argv[5]),          /* greutate */
            atoi(argv[6]),          /* durata traversare (ms) */
            argv[7]                 /* fisier log */
        );
    }

    int n = 60;
    unsigned seed = (unsigned)time(NULL);
    int mod = 0; /* 0 = aleator, 1 = scenariu1, 2 = scenariu2 */

    if (argc > 1 && strcmp(argv[1], "scenariu1") == 0) {
        mod = 1;
        n = 21;
        if (argc > 2) snprintf(nume_log, sizeof(nume_log), "%s", argv[2]);
    } else if (argc > 1 && strcmp(argv[1], "scenariu2") == 0) {
        mod = 2;
        n = 21;
        if (argc > 2) snprintf(nume_log, sizeof(nume_log), "%s", argv[2]);
    } else {
        if (argc > 1) n = atoi(argv[1]);
        if (argc > 2) seed = (unsigned)strtoul(argv[2], NULL, 10);
        if (argc > 3) snprintf(nume_log, sizeof(nume_log), "%s", argv[3]);
    }
    if (n < 1) n = 1;
    if (n > MAX_MASINI) n = MAX_MASINI;

    FILE *f = fopen(nume_log, "
