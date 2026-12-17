# Podul cu greutate limitată

**Valorile variantei:** W = 5, K = 2, P = 2.  
**Sincronizare:** procese, memorie partajată și obiecte cu nume (`shm_open`/`mmap` și semafoare cu nume `sem_open` pe Linux; `CreateFileMapping`/`MapViewOfFile` și `CreateSemaphore` cu nume pe Windows).

## Arhitectura soluției
- Starea comună (`StarePartajata`: `greutate_pod`, `nr_pe_pod`, `sens_pod`, `timp_start`, vectorul `coada[]` și informațiile din `cereri[]`) este alocată în memorie partajată, accesibilă tuturor proceselor-mașină.
- Semaforul binar cu nume `lacat` (valoare inițială 1) protejează exclusiv accesul la memoria partajată și scrierea în fișierul de log.
- Fiecare proces-mașină `i` are propriul semafor cu nume (`go_i`, valoare inițială 0), pe care așteaptă blocant (fără busy-waiting) până primește permisiunea de intrare.
- Cererile de acces sunt adăugate la finalul vectorului `coada[]`, în ordinea sosirii.
- La fiecare schimbare de stare (`REQ` sau `EXIT`), procesul care deține `lacat` apelează `actualizeaza_coada()`. Funcția parcurge coada de la cea mai veche mașină spre cea mai nouă, actualizează starea podului pentru fiecare mașină admisă și o trezește cu `sem_post` / `ReleaseSemaphore` („predarea ștafetei”).

## Cum sunt respectate regulile f) și g)
Fiecare cerere reține două contoare:
- `depasiri_opus`: câte mașini din **sens opus**, venite după ea, au intrat înaintea ei;
- `depasiri_acelasi`: câte mașini din **același sens**, venite după ea, au intrat înaintea ei.

În `este_permis(poz)`, pe lângă verificările pentru sens (a) și greutate (b), se parcurg toate mașinile mai vechi din coadă (`0 .. poz-1`). Mașina de pe poziția `poz` nu poate intra dacă una din fața ei și-a atins limita:
- același sens și `depasiri_acelasi >= P` (altfel s-ar încălca g);
- sens opus și `depasiri_opus >= K` (altfel s-ar încălca f).

Atunci când o mașină este admisă, se incrementează contorul corespunzător pentru toate mașinile rămase înaintea ei în coadă. Astfel niciun contor nu poate depăși K = 2, respectiv P = 2.

## De ce f) și g) nu contrazic regula e)
Regula e) interzice ca o mașină să fie ținută pe loc **fără motiv**, aplicându-se doar când pe pod nu sunt mașini din sens opus, greutatea ei încape și **nu așteaptă nicio mașină din sens opus**.
- **f)** blochează o mașină doar când există cel puțin o mașină din sens opus care așteaptă (`depasiri_opus == K`). În acest caz, condiția din e) nu este îndeplinită, deci regulile nu se suprapun.
- **g)** blochează o mașină doar când o mașină mai veche, din același sens, a fost deja depășită de P ori — exact motivul permis de e) pentru a preveni depășirea a P+1-a oară.
- **Lipsa blocajului și a înfometării:** Prima mașină din coadă (`poz = 0`) nu are pe nimeni în fața ei, deci nu poate fi oprită de f) sau g). De îndată ce podul se eliberează sau ajunge în sensul ei și îi încape greutatea, intră garantat.
