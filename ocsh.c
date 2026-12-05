/*
 * ocsh : mini-shell en C (Systèmes d'Exploitation -- UIR/ESIN)
 *
 * Appels système utilisés directement : fork, execvp, waitpid, pipe, dup2,
 * open, close, chdir, getcwd, sigaction, kill/_exit.
 *
 * Jalons couverts :
 *  1. REPL : lecture -> découpage -> fork() -> execvp() -> wait()
 *  2. Builtins + alias de la table ; redirections > >> < via dup2
 *  3. Pipes "->" (pipe) ; arrière-plan & ; signaux SIGINT / SIGCHLD
 *  4. Variables : $VAR ${VAR} export $? $! $$
 *  5. Substitution $(...) et `...` ; ~/.ocshrc ; historique ; complétion
 *  6. Mode script : ocsh script.ocs (if / for / while) ; jobs
 */
/* [C00 · Historique] git log --oneline, du plus ancien au plus récent */
/* [C01 · Youssef] chore: init du projet (includes, constantes, état global, buffer dynamique) */
/* [C02 · Youssef] feat(lexer): découpage de la ligne en tokens (mots, ->, >, >>, <, &) */
/* [C03 · Omar] feat(builtins): go, quit, path, say, info, past, osinfo + historique + alias de commandes */
/* [C04 · Omar] feat(jobs): processus en arrière-plan et handlers SIGCHLD / SIGINT */
/* [C00 · Historique] fin de l'historique -------------------------------- */
#define _GNU_SOURCE
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>


/* [C01 · Youssef] constantes : tailles maximales des tables (tokens, jobs, historique, variables, alias) */
#define MAXARGS 128
#define MAXCMD 16
#define MAXTOK 512
#define MAXJOBS 64
#define MAXHIST 1000
#define MAXVARS 256
#define MAXALIAS 64

/* ------------------------------------------------------------------ */
/* État global                                                         */
/* ------------------------------------------------------------------ */
static int last_status = 0;      /* $?  */
static pid_t last_bg_pid = 0;    /* $!  */
static int interactive = 0;

/* [C01 · Youssef] buffer dynamique réutilisé par le lexer, expand et run_capture */
/* ---------- petit buffer dynamique ---------- */
typedef struct { char *p; size_t n, cap; } buf_t;

static void b_add(buf_t *b, const char *s, size_t k) {
    if (b->n + k + 1 > b->cap) {
        b->cap = (b->n + k + 1) * 2;
        b->p = realloc(b->p, b->cap);
        if (!b->p) { perror("realloc"); exit(1); }
    }
    memcpy(b->p + b->n, s, k);
    b->n += k;
    b->p[b->n] = '\0';
}
static void b_ch(buf_t *b, char c) { b_add(b, &c, 1); }

/* [C04 · Omar] jobs : table des processus lancés avec &, handlers SIGCHLD et SIGINT, add_job, report_jobs */
/* ---------- jobs (processus en arrière-plan) ---------- */
typedef struct { pid_t pid; volatile int state; int status; char text[80]; } job_t;
static job_t jobs[MAXJOBS];       /* state: 0 libre, 1 actif, 2 terminé */

static void on_chld(int sig) {
    (void)sig;
    int e = errno;
    for (int i = 0; i < MAXJOBS; i++) {
        if (jobs[i].state == 1) {
            int st;
            pid_t r = waitpid(jobs[i].pid, &st, WNOHANG);
            if (r > 0) { jobs[i].status = st; jobs[i].state = 2; }
        }
    }
    errno = e;
}

static void on_int(int sig) {
    (void)sig;
    ssize_t r = write(STDOUT_FILENO, "\n", 1);
    (void)r;
}

static void add_job(pid_t pid, const char *text) {
    for (int i = 0; i < MAXJOBS; i++) {
        if (jobs[i].state == 0) {
            jobs[i].pid = pid;
            jobs[i].status = 0;
            snprintf(jobs[i].text, sizeof jobs[i].text, "%s", text);
            jobs[i].state = 1;
            return;
        }
    }
}

static void report_jobs(void) {
    on_chld(0); /* rattrape un SIGCHLD éventuellement manqué */
    for (int i = 0; i < MAXJOBS; i++) {
        if (jobs[i].state == 2) {
            if (interactive)
                fprintf(stderr, "[ocsh] processus %d terminé (%s)\n", (int)jobs[i].pid, jobs[i].text);
            jobs[i].state = 0;
        }
    }
}

/* [C03 · Omar] historique des commandes (tableau borné à MAXHIST entrées) */
/* ---------- historique ---------- */
static char *hist[MAXHIST];
static int nhist = 0;

static void add_hist(const char *l) {
    if (nhist == MAXHIST) { free(hist[0]); memmove(hist, hist + 1, (MAXHIST - 1) * sizeof(char *)); nhist--; }
    hist[nhist++] = strdup(l);
}

/* [C03 · Omar] builtins de base : go (cd), quit (exit), path (pwd), say (echo) */
/* ------------------------------------------------------------------ */
/* Builtins                                                            */
/* ------------------------------------------------------------------ */
static int b_go(int argc, char **argv) {
    const char *d = argc > 1 ? argv[1] : getenv("HOME");
    if (d && !strcmp(d, "-")) d = getenv("OLDPWD");
    if (!d) { fprintf(stderr, "go: répertoire non défini\n"); return 1; }
    char old[PATH_MAX], now[PATH_MAX];
    if (!getcwd(old, sizeof old)) old[0] = '\0';
    if (chdir(d) < 0) { fprintf(stderr, "go: %s: %s\n", d, strerror(errno)); return 1; }
    setenv("OLDPWD", old, 1);
    if (getcwd(now, sizeof now)) setenv("PWD", now, 1);
    return 0;
}

static int b_quit(int argc, char **argv) {
    int n = argc > 1 ? atoi(argv[1]) : last_status;
    fflush(NULL);
    exit(n);
}

static int b_path(int argc, char **argv) {
    (void)argc; (void)argv;
    char cwd[PATH_MAX];
    if (!getcwd(cwd, sizeof cwd)) { perror("path"); return 1; }
    printf("%s\n", cwd);
    return 0;
}

static int b_say(int argc, char **argv) {
    int i = 1, nl = 1;
    if (argc > 1 && !strcmp(argv[1], "-n")) { nl = 0; i = 2; }
    for (; i < argc; i++) {
        fputs(argv[i], stdout);
        if (i + 1 < argc) putchar(' ');
    }
    if (nl) putchar('\n');
    return 0;
}

/* [C03 · Omar] builtins info, past, osinfo (b_info est défini plus bas, après la table) */
static int b_info(int argc, char **argv);
static int b_past(int argc, char **argv) {
    (void)argc; (void)argv;
    for (int i = 0; i < nhist; i++) printf("%5d  %s\n", i + 1, hist[i]);
    return 0;
}

static int b_osinfo(int argc, char **argv) {
    (void)argc; (void)argv;
    printf("Systèmes d'Exploitation -- UIR/ESIN\n");
    return 0;
}

/* [C04 · Omar] builtin jobs : liste les processus en arrière-plan */
static int b_jobs(int argc, char **argv) {
    (void)argc; (void)argv;
    for (int i = 0; i < MAXJOBS; i++)
        if (jobs[i].state == 1) printf("[%d] En cours  %s\n", (int)jobs[i].pid, jobs[i].text);
    return 0;
}

/* [C03 · Omar] table des builtins : nom, fonction, ligne d'aide (utilisée par info et --info) */
typedef int (*bfn)(int, char **);
static const struct { const char *name; bfn fn; const char *help; } builtins[] = {
    {"go",     b_go,     "go [dir]        change de répertoire        (bash: cd)"},
    {"quit",   b_quit,   "quit [n]        quitte le shell             (bash: exit)"},
    {"path",   b_path,   "path            affiche le répertoire       (bash: pwd)"},
    {"say",    b_say,    "say [-n] texte  affiche du texte            (bash: echo)"},
    {"info",   b_info,   "info            affiche cette aide          (bash: help)"},
    {"past",   b_past,   "past            historique des commandes    (bash: history)"},
    {"osinfo", b_osinfo, "osinfo          informations du cours"},
    /* [C04 · Omar] ligne ajoutée à la table : jobs */
    {"jobs",   b_jobs,   "jobs            liste les processus en arrière-plan"},
};
#define NB ((int)(sizeof builtins / sizeof builtins[0]))

/* [C03 · Omar] alias de commandes : noms ocsh -> commandes réelles (list -> ls, ...) */
static const struct { const char *oc, *bash; } aliases[] = {
    {"list", "ls"}, {"show", "cat"}, {"copy", "cp"}, {"move", "mv"},
    {"del", "rm"}, {"newdir", "mkdir"}, {"newfile", "touch"},
};
#define NA ((int)(sizeof aliases / sizeof aliases[0]))

static int b_info(int argc, char **argv) {
    (void)argc; (void)argv;
    printf("ocsh -- builtins :\n");
    for (int i = 0; i < NB; i++) printf("  %s\n", builtins[i].help);
    printf("alias de commandes :\n");
    for (int i = 0; i < NA; i++) printf("  %-8s -> %s\n", aliases[i].oc, aliases[i].bash);
    printf("opérateurs : ->  (pipe)   >  >>  <   &   $(...)  `...`\n");
    printf("aide d'une commande : <commande> --info   (et non --help)\n");
    printf("les noms bash (ls, cat, cd, echo, |, ...) ne sont pas reconnus\n");
    return 0;
}

static bfn find_builtin(const char *name) {
    for (int i = 0; i < NB; i++)
        if (!strcmp(builtins[i].name, name)) return builtins[i].fn;
    return NULL;
}

/* [C02 · Youssef] lexer : un token est un mot (quotes et antislash gérés) ou un opérateur ; # = commentaire */
/* ------------------------------------------------------------------ */
/* Découpage (tokenizer) : mots, "->", >, >>, <, &                      */
/* ------------------------------------------------------------------ */
enum { T_WORD, T_PIPE, T_OUT, T_APP, T_IN, T_BG };
typedef struct { char *s; int op; } tok_t;

static int tokenize(const char *s, tok_t *t, int max) {
    int n = 0;
    size_t i = 0;
    while (s[i]) {
        if (isspace((unsigned char)s[i])) { i++; continue; }
        if (s[i] == '#') break;
        if (n >= max - 1) return -1;
        if (s[i] == '-' && s[i + 1] == '>') { t[n++] = (tok_t){NULL, T_PIPE}; i += 2; continue; }
        if (s[i] == '>' && s[i + 1] == '>') { t[n++] = (tok_t){NULL, T_APP}; i += 2; continue; }
        if (s[i] == '>') { t[n++] = (tok_t){NULL, T_OUT}; i++; continue; }
        if (s[i] == '<') { t[n++] = (tok_t){NULL, T_IN}; i++; continue; }
        if (s[i] == '&') { t[n++] = (tok_t){NULL, T_BG}; i++; continue; }
        buf_t b = {0};
        b_add(&b, "", 0);
        while (s[i] && !isspace((unsigned char)s[i]) && s[i] != '<' && s[i] != '>' &&
               s[i] != '&' && !(s[i] == '-' && s[i + 1] == '>')) {
            if (s[i] == '\\' && s[i + 1]) { b_ch(&b, s[i + 1]); i += 2; }
            else if (s[i] == '\'') {
                i++;
                while (s[i] && s[i] != '\'') b_ch(&b, s[i++]);
                if (s[i]) i++;
            } else if (s[i] == '"') {
                i++;
                while (s[i] && s[i] != '"') {
                    if (s[i] == '\\' && s[i + 1] && strchr("\"\\$`", s[i + 1])) i++;
                    b_ch(&b, s[i++]);
                }
                if (s[i]) i++;
            } else b_ch(&b, s[i++]);
        }
        t[n++] = (tok_t){b.p, T_WORD};
    }
    return n;
}

