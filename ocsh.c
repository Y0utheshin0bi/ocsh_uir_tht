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
/* [C05 · Youssef] feat(exec): moteur d'exécution (fork/execvp/waitpid, pipes ->, redirections) */
/* [C06 · Omar] feat(noms): alias utilisateur, noms bash interdits, --info à la place de --help */
/* [C07 · Youssef] feat(variables): $VAR ${VAR} $? $! $$, export, unset, affectations VAR=valeur */
/* [C08 · Omar] feat(subst): substitution de commandes $(...) et `...` */
/* [C09 · Omar] feat(script): mode script (if / for / while) et builtin source */
/* [C10 · Youssef] feat(editeur): éditeur de ligne termios (flèches, historique, Ctrl-A/E/K/U/W/L) */
/* [C11 · Anass] feat(prompt): prompt user@host:chemin, couleurs ANSI, ~/.ocshrc */
/* [C12 · Omar] feat(completion): complétion Tab (commandes, fichiers, affichage en colonnes) */
/* [C13 · Youssef] feat(main): boucle REPL, signaux, modes -c et script, expansion !! et !n */
/* [C14 · Anass] fix(lexer): '|' refusé avec un message clair au lieu d'être pris pour un mot */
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
#include <dirent.h>  /* [C12 · Omar] opendir / readdir : complétion */
#include <sys/ioctl.h>  /* [C10 · Youssef] ioctl : taille du terminal */
#include <sys/stat.h>  /* [C12 · Omar] stat : fichier ou dossier ? */
#include <sys/types.h>
#include <termios.h>  /* [C10 · Youssef] termios : mode brut */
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
/* [C11 · Anass] drapeau couleurs : actif seulement sur un vrai terminal et sans NO_COLOR */
static int use_color = 0;        /* couleurs ANSI (terminal + pas de NO_COLOR) */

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

/* [C07 · Youssef] table des variables du shell (find_var, set_var, get_var, is_assign) */
/* ---------- variables du shell ---------- */
typedef struct { char *name, *val; int exported; } var_t;
static var_t vars[MAXVARS];
static int nvars = 0;

static var_t *find_var(const char *n) {
    for (int i = 0; i < nvars; i++)
        if (!strcmp(vars[i].name, n)) return &vars[i];
    return NULL;
}

static void set_var(const char *n, const char *v) {
    var_t *x = find_var(n);
    if (!x) {
        if (nvars >= MAXVARS) { fprintf(stderr, "ocsh: trop de variables\n"); return; }
        x = &vars[nvars++];
        x->name = strdup(n);
        x->val = NULL;
        x->exported = (getenv(n) != NULL);
    }
    free(x->val);
    x->val = strdup(v);
    if (x->exported) setenv(n, v, 1);
}

static const char *get_var(const char *n) {
    var_t *x = find_var(n);
    if (x) return x->val;
    const char *e = getenv(n);
    return e ? e : "";
}

static int is_assign(const char *s) {
    if (!(isalpha((unsigned char)*s) || *s == '_')) return 0;
    while (isalnum((unsigned char)*s) || *s == '_') s++;
    return *s == '=';
}

/* [C06 · Omar] alias définis par l'utilisateur (commande alias) */
/* ---------- alias utilisateur ---------- */
typedef struct { char *name; char *argv[MAXARGS]; int argc; } ualias_t;
static ualias_t ualias[MAXALIAS];
static int nualias = 0;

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

/* [C05 · Youssef] prototype de execute_line (appelée aussi par run_script et run_capture) */
/* ------------------------------------------------------------------ */
/* Prototypes                                                          */
/* ------------------------------------------------------------------ */
static int execute_line(const char *line);
/* [C09 · Omar] prototype de run_script (utilisée par source et par ~/.ocshrc) */
static int run_script(const char *path);
/* [C08 · Omar] prototype de run_capture (utilisée par expand) */
static char *run_capture(const char *cmd);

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

/* [C07 · Youssef] builtins export et unset (synchronisés avec l'environnement) */
static int b_export(int argc, char **argv) {
    for (int i = 1; i < argc; i++) {
        char *eq = strchr(argv[i], '=');
        if (eq) {
            char *name = strndup(argv[i], eq - argv[i]);
            set_var(name, eq + 1);
            var_t *x = find_var(name);
            x->exported = 1;
            setenv(name, eq + 1, 1);
            free(name);
        } else {
            var_t *x = find_var(argv[i]);
            if (!x) { set_var(argv[i], get_var(argv[i])); x = find_var(argv[i]); }
            x->exported = 1;
            setenv(argv[i], x->val, 1);
        }
    }
    return 0;
}

static int b_unset(int argc, char **argv) {
    for (int i = 1; i < argc; i++) {
        for (int k = 0; k < nvars; k++) {
            if (!strcmp(vars[k].name, argv[i])) {
                free(vars[k].name); free(vars[k].val);
                vars[k] = vars[--nvars];
                break;
            }
        }
        unsetenv(argv[i]);
    }
    return 0;
}

/* [C06 · Omar] builtin alias : stocke nom -> argv, résolu plus tard dans resolve() */
static int b_alias(int argc, char **argv) {
    if (argc == 1) {
        for (int i = 0; i < nualias; i++) {
            printf("alias %s=", ualias[i].name);
            for (int j = 0; j < ualias[i].argc; j++) printf("%s%s", j ? " " : "", ualias[i].argv[j]);
            putchar('\n');
        }
        return 0;
    }
    for (int i = 1; i < argc; i++) {
        char *eq = strchr(argv[i], '=');
        if (!eq || eq == argv[i]) { fprintf(stderr, "alias: usage: alias nom=commande\n"); return 1; }
        if (nualias >= MAXALIAS) { fprintf(stderr, "alias: table pleine\n"); return 1; }
        ualias_t *a = &ualias[nualias];
        a->name = strndup(argv[i], eq - argv[i]);
        a->argc = 0;
        char *val = strdup(eq + 1), *save = NULL;
        for (char *w = strtok_r(val, " \t", &save); w && a->argc < MAXARGS - 1; w = strtok_r(NULL, " \t", &save))
            a->argv[a->argc++] = strdup(w);
        free(val);
        if (a->argc > 0) nualias++;
    }
    return 0;
}

/* [C04 · Omar] builtin jobs : liste les processus en arrière-plan */
static int b_jobs(int argc, char **argv) {
    (void)argc; (void)argv;
    for (int i = 0; i < MAXJOBS; i++)
        if (jobs[i].state == 1) printf("[%d] En cours  %s\n", (int)jobs[i].pid, jobs[i].text);
    return 0;
}

/* [C09 · Omar] builtin source et . : exécute un fichier de commandes */
static int b_source(int argc, char **argv) {
    if (argc < 2) { fprintf(stderr, "source: fichier manquant\n"); return 1; }
    return run_script(argv[1]);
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
    /* [C07 · Youssef] lignes ajoutées à la table : export, unset */
    {"export", b_export, "export V[=val]  exporte une variable"},
    {"unset",  b_unset,  "unset V         supprime une variable"},
    /* [C06 · Omar] ligne ajoutée à la table : alias */
    {"alias",  b_alias,  "alias n=cmd     définit un alias"},
    /* [C04 · Omar] ligne ajoutée à la table : jobs */
    {"jobs",   b_jobs,   "jobs            liste les processus en arrière-plan"},
    /* [C09 · Omar] lignes ajoutées à la table : source et . */
    {"source", b_source, "source fichier  exécute un script"},
    {".",      b_source, ".  fichier      idem source"},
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

/* [C07 · Youssef] expansion : variables, ${VAR}, $?, $!, $$ (respecte les quotes simples et doubles) */
/* ------------------------------------------------------------------ */
/* Expansion : variables, $(...), backticks                            */
/* ------------------------------------------------------------------ */
static char *expand(const char *s) {
    buf_t b = {0};
    b_add(&b, "", 0);
    int sq = 0, dq = 0;
    for (size_t i = 0; s[i];) {
        char c = s[i];
        if (c == '\\' && !sq && s[i + 1]) { b_ch(&b, c); b_ch(&b, s[i + 1]); i += 2; continue; }
        if (c == '\'' && !dq) { sq = !sq; b_ch(&b, c); i++; continue; }
        if (c == '"' && !sq) { dq = !dq; b_ch(&b, c); i++; continue; }
        /* [C08 · Omar] expand : substitution `...` (backticks) */
        if (!sq && c == '`') {
            size_t j = i + 1;
            while (s[j] && s[j] != '`') j++;
            char *sub = strndup(s + i + 1, j - i - 1);
            char *o = run_capture(sub);
            b_add(&b, o, strlen(o));
            free(o); free(sub);
            i = s[j] ? j + 1 : j;
            continue;
        }
        if (!sq && c == '$') {
            char nx = s[i + 1];
            /* [C08 · Omar] expand : substitution $(...) avec parenthèses imbriquées */
            if (nx == '(') {
                int d = 1;
                size_t j = i + 2;
                for (; s[j]; j++) {
                    if (s[j] == '(') d++;
                    else if (s[j] == ')' && --d == 0) break;
                }
                char *sub = strndup(s + i + 2, j - i - 2);
                char *o = run_capture(sub);
                b_add(&b, o, strlen(o));
                free(o); free(sub);
                i = s[j] ? j + 1 : j;
                continue;
            }
            if (nx == '{') {
                size_t j = i + 2;
                while (s[j] && s[j] != '}') j++;
                char *name = strndup(s + i + 2, j - i - 2);
                const char *v = get_var(name);
                b_add(&b, v, strlen(v));
                free(name);
                i = s[j] ? j + 1 : j;
                continue;
            }
            if (nx == '?' || nx == '!' || nx == '$') {
                char tmp[32];
                int v = nx == '?' ? last_status : nx == '!' ? (int)last_bg_pid : (int)getpid();
                snprintf(tmp, sizeof tmp, "%d", v);
                b_add(&b, tmp, strlen(tmp));
                i += 2;
                continue;
            }
            if (isalpha((unsigned char)nx) || nx == '_') {
                size_t j = i + 1;
                while (isalnum((unsigned char)s[j]) || s[j] == '_') j++;
                char *name = strndup(s + i + 1, j - i - 1);
                const char *v = get_var(name);
                b_add(&b, v, strlen(v));
                free(name);
                i = j;
                continue;
            }
        }
        b_ch(&b, c);
        i++;
    }
    return b.p;
}

/* [C08 · Omar] run_capture : fork + pipe, lit la sortie du fils (sans le retour à la ligne final) */
/* Exécute cmd dans un fils et capture sa sortie standard. */
static char *run_capture(const char *cmd) {
    int p[2];
    if (pipe(p) < 0) return strdup("");
    fflush(NULL);
    pid_t pid = fork();
    if (pid < 0) { close(p[0]); close(p[1]); return strdup(""); }
    if (pid == 0) {
        close(p[0]);
        dup2(p[1], STDOUT_FILENO);
        close(p[1]);
        signal(SIGINT, SIG_DFL);
        int st = execute_line(cmd);
        fflush(NULL);
        _exit(st);
    }
    close(p[1]);
    buf_t b = {0};
    b_add(&b, "", 0);
    char tmp[4096];
    for (;;) {
        ssize_t k = read(p[0], tmp, sizeof tmp);
        if (k > 0) b_add(&b, tmp, (size_t)k);
        else if (k < 0 && errno == EINTR) continue;
        else break;
    }
    close(p[0]);
    int st;
    while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
    while (b.n && b.p[b.n - 1] == '\n') b.p[--b.n] = '\0';
    return b.p;
}

/* [C02 · Youssef] lexer : un token est un mot (quotes et antislash gérés) ou un opérateur ; # = commentaire */
/* ------------------------------------------------------------------ */
/* Découpage (tokenizer) : mots, "->", >, >>, <, &                      */
/* ------------------------------------------------------------------ */
/* [C14 · Anass] fix : nouveau token T_BAD pour le caractère | */
enum { T_WORD, T_PIPE, T_OUT, T_APP, T_IN, T_BG, T_BAD };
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
        /* [C14 · Anass] fix : | devient un token d'erreur (au lieu d'un caractère de mot) */
        if (s[i] == '|') { t[n++] = (tok_t){NULL, T_BAD}; i++; continue; } /* '|' interdit : on utilise -> */
        buf_t b = {0};
        b_add(&b, "", 0);
        while (s[i] && !isspace((unsigned char)s[i]) && s[i] != '<' && s[i] != '>' &&
               /* [C14 · Anass] fix : le caractère | arrête un mot */
               s[i] != '&' && s[i] != '|' && !(s[i] == '-' && s[i + 1] == '>')) {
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

/* [C05 · Youssef] cmd_t : une commande = argv + redirections (entrée, sortie, ajout) */
/* ------------------------------------------------------------------ */
/* Exécution                                                           */
/* ------------------------------------------------------------------ */
typedef struct {
    char *argv[MAXARGS];
    int argc;
    char *in, *out;
    int app;
} cmd_t;

/* [C06 · Omar] resolve : applique les alias utilisateur puis les alias de commandes */
static void resolve(cmd_t *c) {
    if (c->argc == 0) return;
    for (int k = 0; k < nualias; k++) {
        if (!strcmp(c->argv[0], ualias[k].name)) {
            int m = ualias[k].argc;
            if (c->argc - 1 + m >= MAXARGS) break;
            memmove(&c->argv[m], &c->argv[1], c->argc * sizeof(char *)); /* garde le NULL final */
            for (int j = 0; j < m; j++) c->argv[j] = ualias[k].argv[j];
            c->argc += m - 1;
            break;
        }
    }
    for (int k = 0; k < NA; k++) {
        if (!strcmp(c->argv[0], aliases[k].oc)) {
            c->argv[0] = (char *)aliases[k].bash;
            /* [C11 · Anass] list -> ls reçoit --color=auto quand les couleurs sont actives */
            /* list -> ls avec couleurs (auto : désactivées si la sortie n'est pas un terminal) */
            if (use_color && !strcmp(aliases[k].bash, "ls") && c->argc + 1 < MAXARGS) {
                memmove(&c->argv[2], &c->argv[1], c->argc * sizeof(char *)); /* garde le NULL final */
                c->argv[1] = "--color=auto";
                c->argc++;
            }
            break;
        }
    }
}

/* [C06 · Omar] noms bash interdits + check_cmd (refuse ls, cat, cd... et traduit --info) */
/* Noms bash interdits : ocsh ne connaît que ses propres noms. */
static const struct { const char *bash, *oc; } forbidden[] = {
    {"cd", "go"},     {"exit", "quit"}, {"pwd", "path"},   {"echo", "say"},
    {"help", "info"}, {"history", "past"},
    {"ls", "list"},   {"cat", "show"},  {"cp", "copy"},    {"mv", "move"},
    {"rm", "del"},    {"mkdir", "newdir"}, {"touch", "newfile"},
};
#define NF ((int)(sizeof forbidden / sizeof forbidden[0]))

/* Vérifie une commande tapée par l'utilisateur (avant résolution des alias).
 * - refuse les noms bash (ls, cat, cd, ...) ;
 * - remplace --info par --help pour la vraie commande, et refuse --help ;
 * Retourne 0 si OK, -1 si erreur (message déjà affiché). */
static int check_cmd(cmd_t *c, int n) {
    if (c->argc == 0) return 0;
    const char *name = c->argv[0];

    for (int k = 0; k < NF; k++) {
        if (!strcmp(name, forbidden[k].bash)) {
            fprintf(stderr, "ocsh: %s: commande inconnue (utilisez '%s')\n", name, forbidden[k].oc);
            return -1;
        }
    }

    int is_oc = 0;
    const char *help = NULL;
    for (int k = 0; k < NA; k++) if (!strcmp(name, aliases[k].oc)) is_oc = 1;
    for (int k = 0; k < NB; k++) if (!strcmp(name, builtins[k].name)) { is_oc = 1; help = builtins[k].help; }
    if (!is_oc) return 0;

    if (!strcmp(name, "show") && c->argc == 1 && n == 1 && !c->in) {
        fprintf(stderr, "show: fichier manquant (usage: show fichier)\n");
        return -1;
    }
    for (int i = 1; i < c->argc; i++) {
        if (!strcmp(c->argv[i], "--help")) {
            fprintf(stderr, "ocsh: '%s --help' n'existe pas, utilisez '%s --info'\n", name, name);
            return -1;
        }
    }
    for (int i = 1; i < c->argc; i++) {
        if (!strcmp(c->argv[i], "--info")) {
            if (help) {                       /* builtin : on affiche sa ligne d'aide */
                c->argv[0] = "say";
                c->argv[1] = (char *)help;
                c->argv[2] = NULL;
                c->argc = 2;
            } else {                          /* alias : la vraie commande reçoit --help */
                c->argv[i] = "--help";
            }
            break;
        }
    }
    return 0;
}

/* [C05 · Youssef] apply_redirs : < > >> via open + dup2 */
static int apply_redirs(const cmd_t *c) {
    if (c->in) {
        int fd = open(c->in, O_RDONLY);
        if (fd < 0) { fprintf(stderr, "ocsh: %s: %s\n", c->in, strerror(errno)); return -1; }
        dup2(fd, STDIN_FILENO);
        close(fd);
    }
    if (c->out) {
        int fd = open(c->out, O_WRONLY | O_CREAT | (c->app ? O_APPEND : O_TRUNC), 0644);
        if (fd < 0) { fprintf(stderr, "ocsh: %s: %s\n", c->out, strerror(errno)); return -1; }
        dup2(fd, STDOUT_FILENO);
        close(fd);
    }
    return 0;
}

/* [C05 · Youssef] status_of : code de retour d'un fils (pour $?) */
static int status_of(int st) {
    if (WIFEXITED(st)) return WEXITSTATUS(st);
    if (WIFSIGNALED(st)) return 128 + WTERMSIG(st);
    return 1;
}

/* [C05 · Youssef] run_pipeline : un fork par commande, pipes entre elles, & pour l'arrière-plan */
static int run_pipeline(cmd_t *c, int n, int bg, const char *text) {
    int fds[MAXCMD][2];
    pid_t pids[MAXCMD];

    for (int i = 0; i < n - 1; i++) {
        if (pipe(fds[i]) < 0) {
            perror("ocsh: pipe");
            for (int k = 0; k < i; k++) { close(fds[k][0]); close(fds[k][1]); }
            return 1;
        }
    }
    fflush(NULL);
    for (int i = 0; i < n; i++) {
        pid_t pid = fork();
        if (pid < 0) { perror("ocsh: fork"); pids[i] = -1; continue; }
        if (pid == 0) {
            /* --- processus fils --- */
            signal(SIGCHLD, SIG_DFL);
            if (bg) {
                signal(SIGINT, SIG_IGN);
                if (i == 0 && !c[i].in) {
                    int dn = open("/dev/null", O_RDONLY);
                    if (dn >= 0) { dup2(dn, STDIN_FILENO); close(dn); }
                }
            } else signal(SIGINT, SIG_DFL);
            if (i > 0) dup2(fds[i - 1][0], STDIN_FILENO);
            if (i < n - 1) dup2(fds[i][1], STDOUT_FILENO);
            for (int k = 0; k < n - 1; k++) { close(fds[k][0]); close(fds[k][1]); }
            if (apply_redirs(&c[i]) < 0) _exit(1);
            if (c[i].argc == 0) _exit(0);
            bfn bi = find_builtin(c[i].argv[0]);
            if (bi) { int r = bi(c[i].argc, c[i].argv); fflush(NULL); _exit(r); }
            execvp(c[i].argv[0], c[i].argv);
            fprintf(stderr, "ocsh: %s: %s\n", c[i].argv[0],
                    errno == ENOENT ? "commande introuvable" : strerror(errno));
            _exit(errno == ENOENT ? 127 : 126);
        }
        pids[i] = pid;
    }
    for (int k = 0; k < n - 1; k++) { close(fds[k][0]); close(fds[k][1]); }

    if (bg) {
        for (int i = 0; i < n; i++) if (pids[i] > 0) add_job(pids[i], text);
        last_bg_pid = pids[n - 1];
        if (interactive) fprintf(stderr, "[%d]\n", (int)last_bg_pid);
        return 0;
    }
    int status = 1;
    for (int i = 0; i < n; i++) {
        if (pids[i] < 0) continue;
        int st;
        while (waitpid(pids[i], &st, 0) < 0) {
            if (errno == EINTR) continue;
            st = 0;
            break;
        }
        if (i == n - 1) status = status_of(st);
    }
    return status;
}

/* [C05 · Youssef] execute_line : découpage, parsing des opérateurs, builtins dans le père, sinon pipeline */
static int execute_line(const char *line) {
    /* [C07 · Youssef] la ligne passe par expand() avant le découpage en tokens */
    char *e = expand(line);
    tok_t t[MAXTOK];
    int nt = tokenize(e, t, MAXTOK);
    free(e);
    if (nt < 0) { fprintf(stderr, "ocsh: ligne trop longue\n"); return last_status = 2; }

    cmd_t cmds[MAXCMD];
    memset(cmds, 0, sizeof cmds);
    int nc = 0, bg = 0, err = 0, status = 0;

    for (int i = 0; i < nt && !err; i++) {
        cmd_t *cur = &cmds[nc];
        switch (t[i].op) {
        case T_WORD:
            if (cur->argc >= MAXARGS - 1) err = 1;
            else cur->argv[cur->argc++] = t[i].s;
            break;
        case T_PIPE:
            if (cur->argc == 0 || nc >= MAXCMD - 1) err = 1;
            else nc++;
            break;
        case T_OUT: case T_APP: case T_IN: {
            int op = t[i].op;
            if (i + 1 >= nt || t[i + 1].op != T_WORD) { err = 1; break; }
            i++;
            if (op == T_IN) cur->in = t[i].s;
            else { cur->out = t[i].s; cur->app = (op == T_APP); }
            break;
        }
        case T_BG:
            if (i != nt - 1) err = 1;
            else bg = 1;
            break;
        /* [C14 · Anass] fix : message clair pour | (utiliser -> pour le pipe) */
        case T_BAD:
            fprintf(stderr, "ocsh: '|' n'existe pas, utilisez '->' pour le pipe\n");
            err = 2;
            break;
        }
    }
    int n = nc + 1;
    if (!err && nc > 0 && cmds[nc].argc == 0) err = 1; /* pipe final sans commande */
    if (err) {
        if (err == 1) fprintf(stderr, "ocsh: erreur de syntaxe\n");
        status = 2;
        goto done;
    }
    if (n == 1 && cmds[0].argc == 0) { status = 0; goto done; }

    /* [C06 · Omar] vérification des noms (check_cmd) puis résolution des alias (resolve) */
    for (int i = 0; i < n; i++) {
        if (check_cmd(&cmds[i], n) < 0) { status = 127; goto done; }
    }

    for (int i = 0; i < n; i++) resolve(&cmds[i]);

    /* [C07 · Youssef] affectations VAR=valeur (sans commande) traitées par le shell lui-même */
    /* affectations VAR=valeur */
    if (n == 1 && !bg) {
        int all = cmds[0].argc > 0;
        for (int k = 0; k < cmds[0].argc; k++) if (!is_assign(cmds[0].argv[k])) all = 0;
        if (all) {
            for (int k = 0; k < cmds[0].argc; k++) {
                char *eq = strchr(cmds[0].argv[k], '=');
                char *name = strndup(cmds[0].argv[k], eq - cmds[0].argv[k]);
                set_var(name, eq + 1);
                free(name);
            }
            status = 0;
            goto done;
        }
        /* builtin dans le processus père (go, quit, export... doivent agir sur le shell) */
        bfn bi = cmds[0].argc ? find_builtin(cmds[0].argv[0]) : NULL;
        if (bi) {
            fflush(NULL);
            int s0 = dup(STDIN_FILENO), s1 = dup(STDOUT_FILENO);
            if (apply_redirs(&cmds[0]) < 0) status = 1;
            else status = bi(cmds[0].argc, cmds[0].argv);
            fflush(stdout);
            dup2(s0, STDIN_FILENO);
            dup2(s1, STDOUT_FILENO);
            close(s0);
            close(s1);
            goto done;
        }
    }
    status = run_pipeline(cmds, n, bg, line);

done:
    for (int i = 0; i < nt; i++) free(t[i].s);
    return last_status = status;
}

/* [C09 · Omar] mode script : blocs if / while / for repérés par find_end et find_else */
/* ------------------------------------------------------------------ */
/* Mode script : if / for / while                                      */
/* ------------------------------------------------------------------ */
static char *trim(char *s) {
    while (isspace((unsigned char)*s)) s++;
    char *e = s + strlen(s);
    while (e > s && isspace((unsigned char)e[-1])) *--e = '\0';
    return s;
}

static int kw(const char *l, const char *k) {
    size_t n = strlen(k);
    return !strncmp(l, k, n) && (l[n] == '\0' || isspace((unsigned char)l[n]));
}

static void strip_kw(char *l, const char *k) {
    size_t n = strlen(l), m = strlen(k);
    if (n >= m && !strcmp(l + n - m, k)) {
        char *q = l + n - m;
        while (q > l && isspace((unsigned char)q[-1])) q--;
        if (q > l && q[-1] == ';') q[-1] = '\0';
    }
}

static int line_kind(char *l) {
    if (kw(l, "if") || kw(l, "for") || kw(l, "while")) return 1;
    if (!strcmp(l, "fi") || !strcmp(l, "done")) return -1;
    return 0;
}

static int find_end(char **L, int i, int to) {
    int depth = 0;
    for (int j = i; j < to; j++) {
        depth += line_kind(trim(L[j]));
        if (depth == 0) return j;
    }
    return -1;
}

static int find_else(char **L, int i, int e) {
    int depth = 0;
    for (int j = i; j < e; j++) {
        char *l = trim(L[j]);
        if (j > i && depth == 1 && !strcmp(l, "else")) return j;
        depth += line_kind(l);
    }
    return -1;
}

static int run_block(char **L, int from, int to) {
    int st = 0;
    for (int i = from; i < to; i++) {
        char *l = trim(L[i]);
        if (!*l || *l == '#' || !strcmp(l, "then") || !strcmp(l, "do")) continue;

        if (kw(l, "if")) {
            strip_kw(l, "then");
            int e = find_end(L, i, to);
            if (e < 0) { fprintf(stderr, "ocsh: 'if' sans 'fi'\n"); return 2; }
            int el = find_else(L, i, e);
            char *cond = trim(l + 2);
            if (execute_line(cond) == 0) st = run_block(L, i + 1, el >= 0 ? el : e);
            else if (el >= 0) st = run_block(L, el + 1, e);
            else st = 0;
            i = e;
        } else if (kw(l, "while")) {
            strip_kw(l, "do");
            int e = find_end(L, i, to);
            if (e < 0) { fprintf(stderr, "ocsh: 'while' sans 'done'\n"); return 2; }
            char *cond = trim(l + 5);
            while (execute_line(cond) == 0) st = run_block(L, i + 1, e);
            i = e;
        } else if (kw(l, "for")) {
            strip_kw(l, "do");
            int e = find_end(L, i, to);
            if (e < 0) { fprintf(stderr, "ocsh: 'for' sans 'done'\n"); return 2; }
            char *p = trim(l + 3);
            char *sp = p;
            while (*sp && !isspace((unsigned char)*sp)) sp++;
            char *var = strndup(p, sp - p);
            sp = trim(sp);
            if (kw(sp, "in")) sp += 2;
            char *ex = expand(sp);
            tok_t t[MAXTOK];
            int nt = tokenize(ex, t, MAXTOK);
            free(ex);
            for (int k = 0; k < nt; k++) {
                if (t[k].op != T_WORD) continue;
                set_var(var, t[k].s);
                st = run_block(L, i + 1, e);
            }
            for (int k = 0; k < nt; k++) free(t[k].s);
            free(var);
            i = e;
        } else {
            st = execute_line(l);
        }
    }
    return st;
}

static int run_script(const char *path) {
    FILE *f = fopen(path, "r");
    if (!f) { fprintf(stderr, "ocsh: %s: %s\n", path, strerror(errno)); return 1; }
    char **L = NULL, *ln = NULL;
    size_t cap = 0;
    int n = 0;
    ssize_t k;
    while ((k = getline(&ln, &cap, f)) > 0) {
        if (ln[k - 1] == '\n') ln[k - 1] = '\0';
        L = realloc(L, (n + 1) * sizeof *L);
        L[n++] = strdup(ln);
    }
    free(ln);
    fclose(f);
    int st = run_block(L, 0, n);
    for (int i = 0; i < n; i++) free(L[i]);
    free(L);
    return st;
}

/* [C10 · Youssef] éditeur de ligne : mode brut termios, ed_t, rafraîchissement compatible UTF-8 */
/* ------------------------------------------------------------------ */
/* Éditeur de ligne (termios) : flèches, historique, Tab, Ctrl-A/E/K... */
/* Aucune bibliothèque externe : mode brut du terminal + read/write.   */
/* ------------------------------------------------------------------ */
#define LINEMAX 4096
#define MAXCAND 2048

static struct termios orig_tio;
static int raw_on = 0;

static void raw_off(void) {
    if (raw_on) { tcsetattr(STDIN_FILENO, TCSADRAIN, &orig_tio); raw_on = 0; }
}

static int raw_enable(void) {
    if (tcgetattr(STDIN_FILENO, &orig_tio) < 0) return -1;
    struct termios t = orig_tio;
    t.c_iflag &= ~(ICRNL | IXON | BRKINT | INPCK | ISTRIP);
    t.c_lflag &= ~(ECHO | ICANON | ISIG | IEXTEN);
    t.c_cc[VMIN] = 1;
    t.c_cc[VTIME] = 0;
    if (tcsetattr(STDIN_FILENO, TCSADRAIN, &t) < 0) return -1;
    raw_on = 1;
    return 0;
}

static void wr(const char *s, size_t n) {
    while (n) {
        ssize_t k = write(STDOUT_FILENO, s, n);
        if (k < 0) { if (errno == EINTR) continue; return; }
        s += k; n -= (size_t)k;
    }
}
static void wrs(const char *s) { wr(s, strlen(s)); }

static int cp_count(const char *s, size_t n) {       /* nombre de caractères UTF-8 */
    int c = 0;
    for (size_t i = 0; i < n; i++) if (((unsigned char)s[i] & 0xC0) != 0x80) c++;
    return c;
}

/* largeur visible : ignore les séquences ANSI ESC [ ... m (couleurs) */
static int vis_len(const char *s) {
    int c = 0;
    for (size_t i = 0; s[i]; i++) {
        if (s[i] == '\033' && s[i + 1] == '[') {
            i += 2;
            while (s[i] && !(s[i] >= '@' && s[i] <= '~')) i++;
            if (!s[i]) break;
            continue;
        }
        if (((unsigned char)s[i] & 0xC0) != 0x80) c++;
    }
    return c;
}

static int term_cols(void) {
    struct winsize w;
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &w) == 0 && w.ws_col > 0) return w.ws_col;
    return 80;
}

typedef struct {
    char buf[LINEMAX];
    size_t len, pos;
    int oldrow, plen;
    const char *prompt;
} ed_t;

static void ed_refresh(ed_t *e) {
    int cols = term_cols();
    char tmp[32];
    if (e->oldrow > 0) { int k = snprintf(tmp, sizeof tmp, "\033[%dA", e->oldrow); wr(tmp, (size_t)k); }
    wrs("\r\033[J");
    wrs(e->prompt);
    wr(e->buf, e->len);
    int total = e->plen + cp_count(e->buf, e->len);
    if (total > 0 && total % cols == 0) wrs("\n\r");
    int endrow = total / cols;
    int cur = e->plen + cp_count(e->buf, e->pos);
    int rpos = cur / cols, col = cur % cols;
    if (endrow > rpos) { int k = snprintf(tmp, sizeof tmp, "\033[%dA", endrow - rpos); wr(tmp, (size_t)k); }
    wrs("\r");
    if (col > 0) { int k = snprintf(tmp, sizeof tmp, "\033[%dC", col); wr(tmp, (size_t)k); }
    e->oldrow = rpos;
}

static void ed_insert(ed_t *e, const char *s, size_t n) {
    if (e->len + n >= LINEMAX) return;
    memmove(e->buf + e->pos + n, e->buf + e->pos, e->len - e->pos);
    memcpy(e->buf + e->pos, s, n);
    e->pos += n; e->len += n;
    e->buf[e->len] = '\0';
}

static void ed_erase(ed_t *e, size_t from, size_t to) {   /* supprime [from, to) */
    if (to <= from) return;
    memmove(e->buf + from, e->buf + to, e->len - to);
    e->len -= to - from;
    e->buf[e->len] = '\0';
    if (e->pos >= to) e->pos -= to - from;
    else if (e->pos > from) e->pos = from;
}

static size_t prev_cp(ed_t *e, size_t p) {
    if (p == 0) return 0;
    p--;
    while (p > 0 && ((unsigned char)e->buf[p] & 0xC0) == 0x80) p--;
    return p;
}
static size_t next_cp(ed_t *e, size_t p) {
    if (p >= e->len) return p;
    p++;
    while (p < e->len && ((unsigned char)e->buf[p] & 0xC0) == 0x80) p++;
    return p;
}

static void ed_set(ed_t *e, const char *s) {
    snprintf(e->buf, LINEMAX, "%s", s);
    e->len = e->pos = strlen(e->buf);
}

/* [C12 · Omar] complétion Tab : candidats (commandes ou fichiers), préfixe commun, affichage en colonnes */
/* ---------- complétion avec Tab ---------- */
typedef struct { char *v[MAXCAND]; int n; } cands_t;

static void cand_add(cands_t *c, const char *s) {
    if (c->n >= MAXCAND) return;
    for (int i = 0; i < c->n; i++) if (!strcmp(c->v[i], s)) return;
    c->v[c->n++] = strdup(s);
}

static int cmp_str(const void *a, const void *b) {
    return strcmp(*(char *const *)a, *(char *const *)b);
}

static int is_forbidden(const char *n) {
    for (int k = 0; k < NF; k++) if (!strcmp(n, forbidden[k].bash)) return 1;
    return 0;
}

static void complete_cmd(cands_t *c, const char *pre) {
    size_t l = strlen(pre);
    for (int i = 0; i < NB; i++)
        if (strcmp(builtins[i].name, ".") && !strncmp(builtins[i].name, pre, l)) cand_add(c, builtins[i].name);
    for (int i = 0; i < NA; i++)
        if (!strncmp(aliases[i].oc, pre, l)) cand_add(c, aliases[i].oc);
    for (int i = 0; i < nualias; i++)
        if (!strncmp(ualias[i].name, pre, l)) cand_add(c, ualias[i].name);
    const char *path = getenv("PATH");
    if (!path || l == 0) return;                 /* sans préfixe : trop de résultats */
    char *pc = strdup(path), *save = NULL;
    for (char *d = strtok_r(pc, ":", &save); d; d = strtok_r(NULL, ":", &save)) {
        DIR *dir = opendir(d);
        if (!dir) continue;
        struct dirent *de;
        while ((de = readdir(dir))) {
            if (strncmp(de->d_name, pre, l) || is_forbidden(de->d_name)) continue;
            char full[PATH_MAX];
            snprintf(full, sizeof full, "%s/%s", d, de->d_name);
            if (access(full, X_OK) == 0) cand_add(c, de->d_name);
        }
        closedir(dir);
    }
    free(pc);
}

static void complete_file(cands_t *c, const char *word) {
    char dir[PATH_MAX], real[PATH_MAX], full[PATH_MAX * 2];
    const char *slash = strrchr(word, '/'), *pre = word;
    size_t dl = 0;
    if (slash) { dl = (size_t)(slash - word) + 1; pre = slash + 1; }
    if (dl >= sizeof dir) return;
    memcpy(dir, word, dl);
    dir[dl] = '\0';
    const char *home = getenv("HOME");
    if (dl >= 2 && dir[0] == '~' && dir[1] == '/' && home) snprintf(real, sizeof real, "%s/%s", home, dir + 2);
    else snprintf(real, sizeof real, "%s", dl ? dir : ".");
    DIR *d = opendir(real);
    if (!d) return;
    size_t pl = strlen(pre);
    struct dirent *de;
    while ((de = readdir(d))) {
        if (de->d_name[0] == '.' && pre[0] != '.') continue;
        if (strncmp(de->d_name, pre, pl)) continue;
        snprintf(full, sizeof full, "%s/%s", real, de->d_name);
        struct stat st;
        int isdir = (stat(full, &st) == 0 && S_ISDIR(st.st_mode));
        snprintf(full, sizeof full, "%s%s%s", dir, de->d_name, isdir ? "/" : "");
        cand_add(c, full);
    }
    closedir(d);
}

static void ed_complete(ed_t *e) {
    size_t start = e->pos;
    while (start > 0 && !isspace((unsigned char)e->buf[start - 1])) start--;
    char word[LINEMAX];
    memcpy(word, e->buf + start, e->pos - start);
    word[e->pos - start] = '\0';

    /* position "commande" : début de ligne ou juste après -> */
    size_t k = start;
    while (k > 0 && isspace((unsigned char)e->buf[k - 1])) k--;
    int first = (k == 0) || (k >= 2 && e->buf[k - 2] == '-' && e->buf[k - 1] == '>');

    cands_t c;
    c.n = 0;
    if (first && !strchr(word, '/') && word[0] != '.' && word[0] != '~') complete_cmd(&c, word);
    else complete_file(&c, word);

    if (c.n == 0) { wrs("\a"); return; }
    qsort(c.v, (size_t)c.n, sizeof c.v[0], cmp_str);

    char common[PATH_MAX];
    snprintf(common, sizeof common, "%s", c.v[0]);
    for (int i = 1; i < c.n; i++) {
        size_t j = 0;
        while (common[j] && common[j] == c.v[i][j]) j++;
        common[j] = '\0';
    }
    size_t wl = strlen(word), cl = strlen(common);
    if (cl > wl || c.n == 1) {
        ed_erase(e, start, e->pos);
        ed_insert(e, common, cl);
        if (c.n == 1 && common[cl - 1] != '/') ed_insert(e, " ", 1);
    } else {                                      /* plusieurs choix : on les affiche */
        size_t maxw = 0;
        for (int i = 0; i < c.n; i++) {
            const char *b = strrchr(c.v[i], '/');
            b = (b && b[1]) ? b + 1 : c.v[i];
            if (b[strlen(b) - 1] == '/' && b == c.v[i]) b = c.v[i];
            size_t w = (size_t)cp_count(b, strlen(b));
            if (w > maxw) maxw = w;
        }
        int cols = term_cols();
        int per = cols / (int)(maxw + 2);
        if (per < 1) per = 1;
        wrs("\r\n");
        for (int i = 0; i < c.n; i++) {
            const char *s = c.v[i];
            size_t sl = strlen(s);
            const char *b = s;
            for (const char *q = s; q < s + sl; q++) if (*q == '/' && q + 1 < s + sl) b = q + 1;
            if (use_color && sl > 0 && s[sl - 1] == '/') { wrs("\033[1;34m"); wrs(b); wrs("\033[0m"); }
            else wrs(b);
            if ((i + 1) % per == 0 || i == c.n - 1) wrs("\r\n");
            else {
                size_t pad = maxw + 2 - (size_t)cp_count(b, strlen(b));
                while (pad--) wrs(" ");
            }
        }
        e->oldrow = 0;
    }
    for (int i = 0; i < c.n; i++) free(c.v[i]);
}

/* [C10 · Youssef] boucle de saisie (touches, flèches, historique) et read_line avec repli sans terminal */
static int key(void) {                            /* lit un octet, -1 si erreur/EOF */
    unsigned char c;
    for (;;) {
        ssize_t k = read(STDIN_FILENO, &c, 1);
        if (k < 0 && errno == EINTR) continue;
        return k == 1 ? c : -1;
    }
}

/* renvoie NULL à la fin de fichier (Ctrl-D sur ligne vide), "" après Ctrl-C */
static char *edit_line(const char *prompt) {
    static ed_t e;
    e.len = e.pos = 0;
    e.buf[0] = '\0';
    e.oldrow = 0;
    e.prompt = prompt;
    e.plen = vis_len(prompt);
    int hidx = nhist;
    char *saved = NULL, *result = NULL;

    if (raw_enable() < 0) return (char *)-1;      /* pas un vrai terminal : repli */
    ed_refresh(&e);

    for (;;) {
        int c = key();
        if (c < 0) { result = e.len ? strdup(e.buf) : NULL; break; }
        if (c == '\r' || c == '\n') {
            e.pos = e.len;
            ed_refresh(&e);
            wrs("\r\n");
            result = strdup(e.buf);
            break;
        }
        if (c == 3) { wrs("^C\r\n"); result = strdup(""); break; }                    /* Ctrl-C */
        if (c == 4) {                                                                 /* Ctrl-D */
            if (e.len == 0) { result = NULL; break; }
            ed_erase(&e, e.pos, next_cp(&e, e.pos));
        } else if (c == 127 || c == 8) ed_erase(&e, prev_cp(&e, e.pos), e.pos);       /* Retour */
        else if (c == 1) e.pos = 0;                                                   /* Ctrl-A */
        else if (c == 5) e.pos = e.len;                                               /* Ctrl-E */
        else if (c == 11) ed_erase(&e, e.pos, e.len);                                 /* Ctrl-K */
        else if (c == 21) ed_erase(&e, 0, e.pos);                                     /* Ctrl-U */
        else if (c == 23) {                                                           /* Ctrl-W */
            size_t f = e.pos;
            while (f > 0 && isspace((unsigned char)e.buf[f - 1])) f--;
            while (f > 0 && !isspace((unsigned char)e.buf[f - 1])) f--;
            ed_erase(&e, f, e.pos);
        } else if (c == 12) { wrs("\033[H\033[2J"); e.oldrow = 0; }                   /* Ctrl-L */
        /* [C12 · Omar] touche Tab branchée sur la complétion */
        else if (c == 9) ed_complete(&e);                                             /* Tab */
        else if (c == 27) {                                                           /* séquences ESC */
            int c2 = key();
            if (c2 == '[' || c2 == 'O') {
                int c3 = key();
                if (c3 == 'A') {                                                      /* flèche haut */
                    if (hidx > 0) {
                        if (hidx == nhist) { free(saved); saved = strdup(e.buf); }
                        ed_set(&e, hist[--hidx]);
                    }
                } else if (c3 == 'B') {                                               /* flèche bas */
                    if (hidx < nhist) {
                        hidx++;
                        ed_set(&e, hidx == nhist ? (saved ? saved : "") : hist[hidx]);
                    }
                } else if (c3 == 'C') e.pos = next_cp(&e, e.pos);                     /* droite */
                else if (c3 == 'D') e.pos = prev_cp(&e, e.pos);                       /* gauche */
                else if (c3 == 'H') e.pos = 0;
                else if (c3 == 'F') e.pos = e.len;
                else if (c3 >= '0' && c3 <= '9') {
                    int c4 = key();
                    if (c4 == '~') {
                        if (c3 == '3') ed_erase(&e, e.pos, next_cp(&e, e.pos));       /* Suppr */
                        else if (c3 == '1' || c3 == '7') e.pos = 0;
                        else if (c3 == '4' || c3 == '8') e.pos = e.len;
                    }
                }
            }
        } else if (c >= 32) {
            char ch = (char)c;
            ed_insert(&e, &ch, 1);
        }
        ed_refresh(&e);
    }
    free(saved);
    raw_off();
    return result;
}

/* renvoie NULL à la fin de fichier ; "" si interrompu */
static char *read_line(const char *prompt) {
    if (interactive) {
        char *r = edit_line(prompt);
        if (r != (char *)-1) return r;
        fputs(prompt, stdout);                     /* repli sans édition */
        fflush(stdout);
    }
    char *ln = NULL;
    size_t cap = 0;
    ssize_t k = getline(&ln, &cap, stdin);
    if (k < 0) {
        int intr = (errno == EINTR);
        free(ln);
        if (intr) { clearerr(stdin); return strdup(""); }
        return NULL;
    }
    if (k > 0 && ln[k - 1] == '\n') ln[k - 1] = '\0';
    return ln;
}

/* [C11 · Anass] prompt dynamique user@host:chemin (~ pour HOME), en couleur si use_color */
/* prompt : ocsh:~/chemin>  (le répertoire courant est affiché) */
static void make_prompt(char *out, size_t n) {
    char cwd[PATH_MAX], host[256], shown[PATH_MAX + 2];
    const char *home = getenv("HOME");
    const char *user = getenv("USER");
    if (!user) user = "user";
    if (gethostname(host, sizeof host) < 0) snprintf(host, sizeof host, "ocsh");
    host[sizeof host - 1] = '\0';
    if (!getcwd(cwd, sizeof cwd)) snprintf(cwd, sizeof cwd, "?");
    size_t hl = home ? strlen(home) : 0;
    if (hl > 1 && !strncmp(cwd, home, hl) && (cwd[hl] == '/' || cwd[hl] == '\0'))
        snprintf(shown, sizeof shown, "~%s", cwd + hl);
    else
        snprintf(shown, sizeof shown, "%s", cwd);
    if (use_color)
        snprintf(out, n, "ocsh:\033[1;32m%s@%s\033[0m:\033[1;34m%s\033[0m> ", user, host, shown);
    else
        snprintf(out, n, "ocsh:%s@%s:%s> ", user, host, shown);
}


/* [C11 · Anass] chargement de ~/.ocshrc au démarrage interactif */
static void load_rc(void) {
    const char *h = getenv("HOME");
    if (!h) return;
    char path[PATH_MAX];
    snprintf(path, sizeof path, "%s/.ocshrc", h);
    if (access(path, R_OK) == 0) run_script(path);
}

/* [C13 · Youssef] main : signaux, modes -c et script, boucle REPL avec !! et !n */
int main(int argc, char **argv) {
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sigemptyset(&sa.sa_mask);
    sa.sa_handler = on_int;          /* pas de SA_RESTART : la lecture est interrompue */
    sigaction(SIGINT, &sa, NULL);
    sa.sa_handler = on_chld;
    sa.sa_flags = SA_RESTART | SA_NOCLDSTOP;
    sigaction(SIGCHLD, &sa, NULL);
    signal(SIGQUIT, SIG_IGN);
    signal(SIGTSTP, SIG_IGN);

    if (argc > 2 && !strcmp(argv[1], "-c")) return execute_line(argv[2]);
    if (argc > 1) return run_script(argv[1]);

    interactive = isatty(STDIN_FILENO);
    use_color = interactive && isatty(STDOUT_FILENO) && !getenv("NO_COLOR");
    atexit(raw_off);
    if (interactive) load_rc();

    for (;;) {
        report_jobs();
        char prompt[PATH_MAX + 32];
        make_prompt(prompt, sizeof prompt);
        char *line = read_line(prompt);
        if (!line) { if (interactive) putchar('\n'); break; }
        char *l = trim(line);
        if (!*l) { free(line); continue; }

        /* expansion d'historique : !! et !n */
        char *hl = NULL;
        if (l[0] == '!' && (l[1] == '!' || isdigit((unsigned char)l[1]))) {
            int idx = l[1] == '!' ? nhist : atoi(l + 1);
            if (idx < 1 || idx > nhist) {
                fprintf(stderr, "ocsh: !%s: événement introuvable\n", l + 1);
                free(line);
                continue;
            }
            hl = strdup(hist[idx - 1]);
            printf("%s\n", hl);
            l = hl;
        }
        add_hist(l);
        execute_line(l);
        free(hl);
        free(line);
    }
    return last_status;
}
