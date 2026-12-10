#define _GNU_SOURCE
#include <errno.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <pthread.h>
#include <sys/ipc.h>
#include <sys/msg.h>
#include <sys/shm.h>
#include <sys/sem.h>

#include "include/ipc.h"

/* ---------------------------------------------------------------------------
 * Parametri da tarare osservando il server (--verbose e stampa finale della
 * stanchezza). Sono stime: il server non espone i valori esatti.
 * ------------------------------------------------------------------------- */
#define REST_SIM_SEC    120.0   /* secondi simulati di riposo per perdere un livello di stanchezza */
#define HANDOVER_LVL    LVL_MED /* livello a cui una postazione fissa viene rimessa in palio */
#define RESERVE_MARGIN  12      /* reputazione: scarto per cui conviene aspettare un collega migliore */

/* ---- Compiti osservabili ---- */
typedef enum { T_NONE = -1, T_CLEAN, T_ORDER, T_SERVE, T_COOK, T_CASH, T_DISH } kind_t;

typedef struct {
    kind_t kind;
    int table;     /* -1 per le postazioni comuni */
    int urgency;
} task_t;

#define MAX_TASKS (MAX_TABLES + 3)

/* ---- Stato condiviso tra i thread del processo ----
 * Tutti i campi mutabili sono letti/scritti solo tenendo il semaforo della
 * lavagna: lo stesso lock serializza sia i thread tra loro sia il server. */
typedef struct {
    int staff_n, tables_n;
    staff_member_t info[MAX_STAFF];
    strategy_t strategy;
    int speed;
    struct timespec t0;

    task_t cur[MAX_STAFF];
    int    fat_lvl[MAX_STAFF][NUM_ROLES];   /* ultimo livello noto per ruolo   */
    double last_left[MAX_STAFF][NUM_ROLES]; /* istante simulato di uscita      */

    shm_blackboard_t       *bb;
    const shm_diningroom_t *din;
    const shm_kitchen_t    *kit;
    const shm_cashdesk_t   *cash;
    int sem_id, fatigue_q;
} team_t;

static team_t T;
static atomic_int running = 0;

/* ======================= Utilità ======================= */

static double sim_now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    double real = (double)(t.tv_sec - T.t0.tv_sec) + (t.tv_nsec - T.t0.tv_nsec) / 1e9;
    return real * T.speed;
}

static void sem_change(int op) {
    struct sembuf sb = { .sem_num = SEMIDX_BLACKBOARD, .sem_op = (short)op, .sem_flg = SEM_UNDO };
    while (semop(T.sem_id, &sb, 1) == -1) {
        if (errno != EINTR) { perror("[CLIENT] semop"); exit(EXIT_FAILURE); }
    }
}
#define LOCK()   sem_change(-1)
#define UNLOCK() sem_change(+1)

static role_t role_of(kind_t k) {
    switch (k) {
    case T_CLEAN: return ROLE_HELPER;
    case T_ORDER:
    case T_SERVE: return ROLE_WAITER;
    case T_COOK:  return ROLE_COOK;
    case T_CASH:  return ROLE_CASHIER;
    case T_DISH:  return ROLE_DISHWASHER;
    default:      return ROLE_NONE;
    }
}

static skill_t skill_of(kind_t k) {
    switch (k) {
    case T_ORDER:
    case T_SERVE: return SKILL_WAITER;
    case T_COOK:  return SKILL_COOK;
    case T_CASH:  return SKILL_CASHIER;
    default:      return SKILL_HELPER;  /* pulizia e lavapiatti */
    }
}

/* Campo della lavagna corrispondente a un compito. */
static int *bb_field(const task_t *t) {
    switch (role_of(t->kind)) {
    case ROLE_WAITER:     return &T.bb->tables[t->table].waiter;
    case ROLE_HELPER:     return &T.bb->tables[t->table].cleaner;
    case ROLE_COOK:       return &T.bb->cook;
    case ROLE_CASHIER:    return &T.bb->cashier;
    case ROLE_DISHWASHER: return &T.bb->dishwasher;
    default:              return NULL;
    }
}

/* ======================= Stanchezza ======================= */

/* Il server notifica solo gli aumenti: la discesa durante il riposo è stimata. */
static int fatigue_est(int w, role_t r) {
    if (r == ROLE_NONE) return 0;
    int lvl = T.fat_lvl[w][r];
    if (lvl == LVL_NONE || role_of(T.cur[w].kind) == r) return lvl;
    int rested = (int)((sim_now() - T.last_left[w][r]) / REST_SIM_SEC);
    return lvl > rested ? lvl - rested : LVL_NONE;
}

/* ======================= Osservazione dello stato ======================= */

static int cook_needed(void) {
    if (T.kit->pending_orders > 0) return 1;
    /* Copre anche l'ordine in preparazione, se non fosse contato tra i pendenti. */
    for (int t = 0; t < T.tables_n; t++) {
        const table_t *tb = &T.din->tables[t];
        if (tb->state == TABLE_TAKEN && tb->food_qty != LVL_NONE && !T.kit->food_ready[t])
            return 1;
    }
    return 0;
}

static int task_done(const task_t *t) {
    const table_t *tb = (t->table >= 0) ? &T.din->tables[t->table] : NULL;
    switch (t->kind) {
    case T_NONE:  return 1;
    case T_CLEAN: return tb->dirt_level == LVL_NONE ||
                         (tb->state != TABLE_TAKEN && tb->state != TABLE_FREED);
    case T_ORDER: return tb->state != TABLE_TAKEN || tb->food_qty != LVL_NONE;
    case T_SERVE: return tb->state != TABLE_TAKEN || !T.kit->food_ready[t->table];
    case T_COOK:  return !cook_needed();
    case T_CASH:  return T.cash->pending_payments == 0;
    case T_DISH:  return T.kit->dirty_plates == LVL_NONE || T.kit->clean_plates == LVL_HIGH;
    }
    return 1;
}

static int collect_tasks(task_t *out) {
    int n = 0;
    for (int t = 0; t < T.tables_n; t++) {
        const table_t *tb = &T.din->tables[t];
        if (tb->state == TABLE_TAKEN) {
            if (tb->dirt_level > LVL_NONE)                       out[n++] = (task_t){ T_CLEAN, t, 6 };
            else if (T.kit->food_ready[t])                       out[n++] = (task_t){ T_SERVE, t, 7 };
            else if (tb->food_qty == LVL_NONE)                   out[n++] = (task_t){ T_ORDER, t, 6 };
        } else if (tb->state == TABLE_FREED && tb->dirt_level > LVL_NONE) {
            out[n++] = (task_t){ T_CLEAN, t, 2 };  /* pulizia anticipata o finale */
        }
    }
    if (cook_needed())                out[n++] = (task_t){ T_COOK, -1, 5 };
    if (T.cash->pending_payments > 0) out[n++] = (task_t){ T_CASH, -1, 7 };
    if (T.kit->dirty_plates > LVL_NONE) {
        int u = 0;
        if (T.kit->clean_plates == LVL_NONE)      u = 8;  /* la cucina è ferma */
        else if (T.kit->clean_plates == LVL_LOW)  u = 5;
        else if (T.kit->dirty_plates >= LVL_HIGH) u = 3;
        if (u) out[n++] = (task_t){ T_DISH, -1, u };
    }
    return n;
}

/* ======================= Punteggi e strategia ======================= */

static int score(int w, kind_t k) {
    const staff_member_t *s = &T.info[w];
    int skill = s->skills[skill_of(k)];
    int fat   = fatigue_est(w, role_of(k));
    int sc;

    if (T.strategy == STRATEGY_REPUTATION) {
        int rel;  /* qualità relazionale, 0..4 */
        switch (k) {
        case T_ORDER: rel = s->traits[TRAIT_PATIENCE] + s->traits[TRAIT_PROFESSIONALITY]; break;
        case T_COOK:  rel = 2 * s->traits[TRAIT_PROFESSIONALITY]; break;
        case T_CASH:  rel = 2 * s->traits[TRAIT_SOCIABILITY]; break;
        default:      rel = 2 * skill; break;
        }
        sc = 6 * rel + 3 * skill;
    } else {
        sc = 10 * skill;  /* profitto: conta solo la velocità */
    }
    sc += 2 * s->traits[TRAIT_RESISTANCE] - 7 * fat;
    if (fat >= LVL_HIGH) sc -= 100;  /* solo se non c'è nessun altro */
    return sc;
}

static int wants_handover(int w) {
    kind_t k = T.cur[w].kind;
    if (k != T_COOK && k != T_CASH && k != T_DISH) return 0;
    return fatigue_est(w, role_of(k)) >= HANDOVER_LVL;
}

static int same_slot(const task_t *a, const task_t *b) {
    return role_of(a->kind) == role_of(b->kind) && a->table == b->table;
}

/* Assegnazione greedy calcolata da ogni thread sullo stesso stato (sotto lock):
 * tutti ottengono lo stesso abbinamento e ciascuno prende solo la propria parte. */
static task_t decide(int me) {
    int busy[MAX_STAFF];
    for (int w = 0; w < T.staff_n; w++)
        busy[w] = !task_done(&T.cur[w]) && !wants_handover(w);
    if (busy[me]) return T.cur[me];  /* niente abbandoni a metà compito */

    task_t open[MAX_TASKS];
    int n = collect_tasks(open);

    /* Scarta i compiti già coperti da un collega occupato. */
    int m = 0;
    for (int i = 0; i < n; i++) {
        int covered = 0;
        for (int w = 0; w < T.staff_n && !covered; w++)
            if (busy[w] && same_slot(&T.cur[w], &open[i])) covered = 1;
        if (!covered) open[m++] = open[i];
    }

    /* Ordina per urgenza decrescente (insertion sort, pochi elementi). */
    for (int i = 1; i < m; i++) {
        task_t x = open[i]; int j = i - 1;
        while (j >= 0 && open[j].urgency < x.urgency) { open[j + 1] = open[j]; j--; }
        open[j + 1] = x;
    }

    int taken[MAX_STAFF];
    memcpy(taken, busy, sizeof taken);

    for (int i = 0; i < m; i++) {
        int best = -1, bs = 0;
        for (int w = 0; w < T.staff_n; w++) {
            if (taken[w]) continue;
            int s = score(w, open[i].kind);
            if (best < 0 || s > bs) { best = w; bs = s; }
        }
        if (best < 0) break;  /* nessuno libero */

        /* Reputazione: per le fasi relazionali conviene attendere un collega
         * nettamente migliore, se è impegnato solo in un breve compito al tavolo. */
        if (T.strategy == STRATEGY_REPUTATION &&
            (open[i].kind == T_ORDER || open[i].kind == T_COOK || open[i].kind == T_CASH)) {
            int wait = 0;
            for (int w = 0; w < T.staff_n && !wait; w++) {
                if (!busy[w] || T.cur[w].table < 0) continue;
                if (score(w, open[i].kind) - bs >= RESERVE_MARGIN) wait = 1;
            }
            if (wait) continue;
        }

        taken[best] = 1;
        if (best == me) return open[i];
    }
    return (task_t){ T_NONE, -1, 0 };
}

/* Aggiorna lavagna e stato locale solo se il compito cambia davvero. */
static void switch_task(int me, task_t nt) {
    task_t old = T.cur[me];
    if (old.kind != T_NONE && nt.kind != T_NONE && same_slot(&old, &nt)) {
        T.cur[me] = nt;  /* es. stesso tavolo: da ordine a consegna */
        return;
    }
    if (old.kind != T_NONE) {
        int *f = bb_field(&old);
        if (f && *f == me) *f = -1;
        T.last_left[me][role_of(old.kind)] = sim_now();
    }
    if (nt.kind != T_NONE) {
        role_t r = role_of(nt.kind);
        T.fat_lvl[me][r] = fatigue_est(me, r);  /* fissa il recupero stimato */
        int *f = bb_field(&nt);
        if (f) *f = me;
    }
    T.cur[me] = nt;
}

/* ======================= Thread del personale ======================= */

static void *worker(void *arg) {
    int me = (int)(intptr_t)arg;
    long period = 50000L / (T.speed > 0 ? T.speed : 1);
    if (period < 200)   period = 200;
    if (period > 20000) period = 20000;

    while (atomic_load(&running)) {
        /* Svuota le notifiche di stanchezza destinate a questo thread. */
        int upd[NUM_ROLES];
        for (int r = 0; r < NUM_ROLES; r++) upd[r] = -1;
        msg_fatigue_t f;
        while (msgrcv(T.fatigue_q, &f, sizeof f - sizeof(long), me + 1, IPC_NOWAIT) != -1)
            if (f.role >= 0 && f.role < NUM_ROLES) upd[f.role] = f.new_lvl;

        LOCK();
        for (int r = 0; r < NUM_ROLES; r++)
            if (upd[r] >= 0) T.fat_lvl[me][r] = upd[r];
        switch_task(me, decide(me));
        UNLOCK();

        usleep((useconds_t)period);
    }

    LOCK();
    switch_task(me, (task_t){ T_NONE, -1, 0 });
    UNLOCK();
    return NULL;
}

/* ======================= Main ======================= */

typedef union {
    long mtype;
    msg_welcome_t welcome;
    msg_instance_t instance;
    msg_instance_done_t done;
    msg_end_t end;
    msg_error_t error;
} any_msg_t;

static pthread_t threads[MAX_STAFF];
static int threads_n = 0;

static void stop_threads(void) {
    atomic_store(&running, 0);
    for (int i = 0; i < threads_n; i++) pthread_join(threads[i], NULL);
    threads_n = 0;
}

static void *attach(key_t key, size_t size, int flags, const char *what) {
    int id = shmget(key, size, 0666);
    void *p = (id == -1) ? (void *)-1 : shmat(id, NULL, flags);
    if (p == (void *)-1) { perror(what); exit(EXIT_FAILURE); }
    return p;
}

static const char *strategy_name(strategy_t s) {
    return s == STRATEGY_REPUTATION ? "reputazione" : "profitto";
}

int main(int argc, char *argv[]) {
    strategy_t cli_strategy = STRATEGY_PROFIT;
    for (int i = 1; i < argc; i++)
        if (strcmp(argv[i], "--strategy") == 0 && i + 1 < argc && strcmp(argv[i + 1], "reputation") == 0)
            cli_strategy = STRATEGY_REPUTATION;

    key_t k_c2s = ftok(TRATTORIA_FTOK_PATH, PROJ_MSG_C2S);
    key_t k_s2c = ftok(TRATTORIA_FTOK_PATH, PROJ_MSG_S2C);
    key_t k_fat = ftok(TRATTORIA_FTOK_PATH, PROJ_MSG_FATIGUE);
    if (k_c2s == -1 || k_s2c == -1 || k_fat == -1) { perror("[CLIENT] ftok (server avviato?)"); return EXIT_FAILURE; }

    int q_c2s = msgget(k_c2s, 0666);
    int q_s2c = msgget(k_s2c, 0666);
    T.fatigue_q = msgget(k_fat, 0666);
    if (q_c2s == -1 || q_s2c == -1 || T.fatigue_q == -1) { perror("[CLIENT] msgget"); return EXIT_FAILURE; }

    /* ---- Saluto ---- */
    msg_hello_t hello;
    memset(&hello, 0, sizeof hello);
    hello.mtype = MSGTYPE_HELLO;
    hello.pid = getpid();
    hello.has_strategy = TR_TRUE;
    hello.strategy = cli_strategy;
    const char *ids[] = { "VR518342", "VR517272", "VR251121" };
    hello.studentid_n = 3;
    for (int i = 0; i < hello.studentid_n; i++)
        strncpy(hello.studentids[i], ids[i], STUDENTID_MAXLEN - 1);
    if (msgsnd(q_c2s, &hello, sizeof hello - sizeof(long), 0) == -1) { perror("[CLIENT] msgsnd"); return EXIT_FAILURE; }

    /* ---- Benvenuto (o errore) ---- */
    any_msg_t msg;
    for (;;) {
        if (msgrcv(q_s2c, &msg, sizeof msg - sizeof(long), 0, 0) == -1) {
            if (errno == EINTR) continue;
            perror("[CLIENT] msgrcv"); return EXIT_FAILURE;
        }
        if (msg.mtype == MSGTYPE_WELCOME) break;
        if (msg.mtype == MSGTYPE_ERROR) {
            fprintf(stderr, "[CLIENT] Errore dal server (%d): %s\n", msg.error.code, msg.error.message);
            return EXIT_FAILURE;
        }
    }
    msg_welcome_t welcome = msg.welcome;
    T.staff_n  = welcome.staff_n  < MAX_STAFF  ? welcome.staff_n  : MAX_STAFF;
    T.tables_n = welcome.tables_n < MAX_TABLES ? welcome.tables_n : MAX_TABLES;
    memcpy(T.info, welcome.staff, sizeof T.info);
    printf("[CLIENT] Gruppo %s: %d membri, %d tavoli%s\n", welcome.group, T.staff_n, T.tables_n,
           welcome.verify_mode ? " (verifica)" : "");

    /* ---- Memorie condivise e semafori ---- */
    T.bb   = attach(ftok(TRATTORIA_FTOK_PATH, PROJ_BLACKBOARD), sizeof(shm_blackboard_t), 0, "[CLIENT] shm lavagna");
    T.din  = attach(ftok(TRATTORIA_FTOK_PATH, PROJ_DININGROOM), sizeof(shm_diningroom_t), SHM_RDONLY, "[CLIENT] shm sala");
    T.kit  = attach(ftok(TRATTORIA_FTOK_PATH, PROJ_KITCHEN), sizeof(shm_kitchen_t), SHM_RDONLY, "[CLIENT] shm cucina");
    T.cash = attach(ftok(TRATTORIA_FTOK_PATH, PROJ_CASHDESK), sizeof(shm_cashdesk_t), SHM_RDONLY, "[CLIENT] shm cassa");
    T.sem_id = semget(ftok(TRATTORIA_FTOK_PATH, PROJ_SEM), SEM_NSEMS, 0666);
    if (T.sem_id == -1) { perror("[CLIENT] semget"); return EXIT_FAILURE; }

    /* ---- Ciclo delle istanze ---- */
    int exit_code = EXIT_SUCCESS;
    for (;;) {
        if (msgrcv(q_s2c, &msg, sizeof msg - sizeof(long), 0, 0) == -1) {
            if (errno == EINTR) continue;
            perror("[CLIENT] msgrcv"); exit_code = EXIT_FAILURE; break;
        }

        if (msg.mtype == MSGTYPE_INSTANCE) {
            stop_threads();  /* per sicurezza, se mancasse un INSTANCE_DONE */

            T.strategy = msg.instance.strategy != STRATEGY_NONE ? msg.instance.strategy : cli_strategy;
            T.speed = msg.instance.speed > 0 ? msg.instance.speed : 1;
            clock_gettime(CLOCK_MONOTONIC, &T.t0);
            memset(T.fat_lvl, 0, sizeof T.fat_lvl);
            memset(T.last_left, 0, sizeof T.last_left);
            for (int i = 0; i < MAX_STAFF; i++) T.cur[i] = (task_t){ T_NONE, -1, 0 };

            /* Notifiche rimaste dall'istanza precedente. */
            msg_fatigue_t f;
            while (msgrcv(T.fatigue_q, &f, sizeof f - sizeof(long), 0, IPC_NOWAIT) != -1) {}

            LOCK();
            for (int t = 0; t < T.tables_n; t++) T.bb->tables[t].waiter = T.bb->tables[t].cleaner = -1;
            T.bb->cook = T.bb->cashier = T.bb->dishwasher = -1;
            UNLOCK();

            if (!welcome.verify_mode)
                printf("[CLIENT] Istanza %d: strategia %s, velocità %d, famiglie %d\n",
                       msg.instance.instance_id, strategy_name(T.strategy), T.speed, msg.instance.families_n);

            atomic_store(&running, 1);
            for (int i = 0; i < T.staff_n; i++) {
                if (pthread_create(&threads[i], NULL, worker, (void *)(intptr_t)i) != 0) {
                    perror("[CLIENT] pthread_create");
                    stop_threads(); exit_code = EXIT_FAILURE; goto out;
                }
                threads_n++;
            }
        } else if (msg.mtype == MSGTYPE_INSTANCE_DONE) {
            stop_threads();
            if (!welcome.verify_mode)
                printf("[CLIENT] Fine istanza %d: tempo medio %.2f, valutazione media %s\n",
                       msg.done.instance_id, msg.done.total_families_time, msg.done.average_families_score_review);
        } else if (msg.mtype == MSGTYPE_END) {
            printf("[CLIENT] Fine simulazione (motivo %d)\n", msg.end.reason);
            break;
        } else if (msg.mtype == MSGTYPE_ERROR) {
            fprintf(stderr, "[CLIENT] Errore dal server (%d): %s\n", msg.error.code, msg.error.message);
            exit_code = EXIT_FAILURE;
            break;
        }
    }

out:
    stop_threads();
    shmdt(T.bb);
    shmdt((void *)T.din);
    shmdt((void *)T.kit);
    shmdt((void *)T.cash);
    return exit_code;
}
