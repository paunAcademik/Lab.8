# Tema SO — Podul cu greutate limitată

## Parametrii variantei
- **W = 5** — greutatea maximă admisă simultan pe pod (tone)
- **K = 2** — numărul maxim de mașini din sens opus care pot intra înaintea unei mașini ce așteaptă
- **P = 2** — numărul maxim de mașini din același sens, sosite ulterior, care pot depăși o mașină ce așteaptă
- **Tipuri de mașini:** doar `NORM` (fără ambulanțe)
- **Mecanisme Linux:** procese (`fork`), memorie partajată POSIX (`shm_open`, `mmap`), semafoare cu nume (`sem_open`, `sem_wait`, `sem_post`), fără *busy-waiting* (*Pass-the-Baton*)
- **Mecanisme Windows:** procese (`CreateProcessA`), memorie partajată (`CreateFileMappingA`, `MapViewOfFile`), semafoare cu nume (`CreateSemaphoreA`, `OpenSemaphoreA`), fără *busy-waiting* (*Pass-the-Baton*)

## Cum sunt respectate regulile f) și g)
În memoria partajată, fiecare mașină aflată în starea `WAITING` reține numărul de ordine al cererii (`req_seq`) și două contoare actualizate atomic la fiecare eveniment `ENTER`:

- **Regula f) (`K = 2`):** `opp_entered` numără câte mașini din sens opus au intrat pe pod după momentul `REQ` al mașinii respective. Cât timp în sensul opus așteaptă cel puțin o mașină cu `opp_entered >= K`, nu se mai admit mașini noi din sensul curent; podul se golește, iar prioritatea trece la sensul cu `opp_entered` maxim (sau, la egalitate, la sensul cu cel mai mic `req_seq`).
- **Regula g) (`P = 2`):** `same_overtaken` numără câte mașini din același sens, cu `req_seq` mai mare, au intrat înaintea mașinii respective. Coada sensului curent este parcursă în ordine FIFO după `req_seq`: dacă o mașină mai grea nu încape momentan și are deja `same_overtaken >= P`, parcurgerea se oprește, blocând depășirea ei de către mașini mai ușoare sosite ulterior până când greutatea de pe pod scade suficient ca ea să intre.

## De ce regulile f) și g) nu contrazic regula e)
Regula **e)** interzice reținerea *fără motiv* a unei mașini: dacă pe pod nu sunt mașini din sens opus, greutatea ei încape și nu așteaptă nicio mașină din sens opus, mașina trebuie să intre.

- **Față de regula f):** blocarea indusă de limita `K` intervine exclusiv când există cel puțin o mașină care așteaptă din sens opus, situație în care premisa regulii e) („nu așteaptă nicio mașină din sens opus”) nu este îndeplinită.
- **Față de regula g):** o mașină mai ușoară este reținută doar când o mașină mai veche și mai grea din același sens a fost deja depășită de `P` ori. Reținerea are un motiv justificat (prevenirea înfometării impusă de regula g) și este temporară: imediat ce mașina grea intră, *Pass-the-Baton* trezește instantaneu și mașinile mai ușoare care încap alături de ea.

## Compilare și rulare

### Linux
```bash
cd linux
gcc -Wall -Wextra -O2 v1_no_starvation.c -o bridge_v1 -pthread -lrt
./bridge_v1 opp log_v1_opp.txt
./bridge_v1 heavy log_v1_heavy.txt

gcc -Wall -Wextra -O2 v2_final_linux.c -o bridge_final -pthread -lrt
./bridge_final 60 bridge_linux.log

gcc -Wall -Wextra -O2 verify_log.c -o verify_log
./verify_log bridge_linux.log
```

### Windows (MinGW)
```bash
cd windows
gcc -Wall -Wextra -O2 v2_final_windows.c -o bridge_win.exe
./bridge_win.exe 60 bridge_windows.log

gcc -Wall -Wextra -O2 ../linux/verify_log.c -o verify_log.exe
./verify_log.exe bridge_windows.log
```
EOF
