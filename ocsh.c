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

