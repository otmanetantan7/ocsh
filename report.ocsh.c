/*
 * ocsh.c - OCSH : mini-shell en langage C
 *
 * Compilation :  gcc -Wall -Wextra -o ocsh ocsh.c
 * Lancement   :  ./ocsh
 *
 * Fonctionnalites :
 *   - invite "ocsh> " et execution des commandes externes (fork + execvp)
 *   - commandes internes : cd, pwd, exit, help, export, NOM=valeur
 *   - redirections : <  >  >>
 *   - tubes (pipes) : cmd1 | cmd2 | cmd3
 *   - sequences : cmd1 ; cmd2
 *   - variables : $NOM, ${NOM}, $? (statut de la derniere commande)
 *   - guillemets simples et doubles, antislash, ~ et commentaires (#)
 *   - interpreteur minimal de scripts sur UNE SEULE LIGNE (blocs
 *     multilignes non pris en charge) :
 *         if cmd; then cmds; else cmds; fi
 *         for VAR in a b c; do cmds; done
 *         while cmd; do cmds; done
 *
 * Non pris en charge : jobs en arriere-plan (&), globbing (*.c),
 * arithmetique, fonctions.
 */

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

#ifndef PATH_MAX
#define PATH_MAX 4096
#endif

#define MAX_LINE   4096
#define MAX_TOKENS 128
#define MAX_ARGS   64
#define MAX_CMDS   16
#define MAX_SEGS   256

/* ------------------------------------------------------------------ */
/* Types et etat global                                               */
/* ------------------------------------------------------------------ */

typedef enum { T_WORD, T_PIPE, T_IN, T_OUT, T_APPEND } TokType;

typedef struct {
    char   *text;           /* NULL pour les operateurs */
    TokType type;
} Token;

typedef struct {
    char *argv[MAX_ARGS];
    int   argc;
    char *in_file;
    char *out_file;
    int   append;
} Command;

static int last_status = 0;                       /* valeur de $?        */
static volatile sig_atomic_t interrupted = 0;     /* Ctrl-C recu         */

static int run_segs(char **segs, int a, int b);

/* ------------------------------------------------------------------ */
/* Affichage de l'invite                                              */
/* ------------------------------------------------------------------ */

static void print_prompt(void)
{
    printf("ocsh> ");
    fflush(stdout);   /* affiche l'invite immediatement */
}

static void on_sigint(int sig)
{
    (void)sig;
    interrupted = 1;
}

/* ------------------------------------------------------------------ */
/* Analyse lexicale                                                   */
/* ------------------------------------------------------------------ */

static void put_char(char *word, size_t *len, size_t cap, char c)
{
    if (*len < cap - 1)
        word[(*len)++] = c;
}

/* Developpe $VAR, ${VAR} ou $? ; *sp pointe sur le '$'. */
static void expand_var(const char **sp, char *word, size_t *len, size_t cap)
{
    const char *s = *sp + 1;
    const char *val = NULL;
    char name[128];
    char num[16];

    if (*s == '?') {
        snprintf(num, sizeof num, "%d", last_status);
        val = num;
        s++;
    } else if (*s == '{') {
        const char *e = strchr(s, '}');
        if (!e || (size_t)(e - s - 1) >= sizeof name) {
            put_char(word, len, cap, '$');
            *sp += 1;
            return;
        }
        memcpy(name, s + 1, (size_t)(e - s - 1));
        name[e - s - 1] = '\0';
        val = getenv(name);
        s = e + 1;
    } else if (isalpha((unsigned char)*s) || *s == '_') {
        size_t k = 0;
        while (isalnum((unsigned char)*s) || *s == '_') {
            if (k < sizeof name - 1)
                name[k++] = *s;
            s++;
        }
        name[k] = '\0';
        val = getenv(name);
    } else {
        put_char(word, len, cap, '$');
        *sp += 1;
        return;
    }

    while (val && *val)
        put_char(word, len, cap, *val++);
    *sp = s;
}

static void free_tokens(Token *toks, int n)
{
    for (int i = 0; i < n; i++)
        free(toks[i].text);
}

/* Decoupe une commande en mots et operateurs. Retourne le nombre de
 * jetons, ou -1 en cas d'erreur. */
static int tokenize(const char *s, Token *toks, int max)
{
    int n = 0;
    char word[MAX_LINE];

    while (*s) {
        while (isspace((unsigned char)*s))
            s++;
        if (!*s)
            break;
        if (n >= max - 1) {
            fprintf(stderr, "ocsh: trop de mots\n");
            goto fail;
        }

        if (*s == '|') {
            toks[n].text = NULL; toks[n++].type = T_PIPE; s++;
            continue;
        }
        if (*s == '<') {
            toks[n].text = NULL; toks[n++].type = T_IN; s++;
            continue;
        }
        if (*s == '>') {
            toks[n].text = NULL;
            if (s[1] == '>') { toks[n++].type = T_APPEND; s += 2; }
            else             { toks[n++].type = T_OUT;    s += 1; }
            continue;
        }

        size_t len = 0;

        /* ~ en debut de mot */
        if (*s == '~' && (s[1] == '\0' || s[1] == '/' || isspace((unsigned char)s[1]))) {
            const char *home = getenv("HOME");
            if (home) {
                while (*home)
                    put_char(word, &len, sizeof word, *home++);
                s++;
            }
        }

        while (*s && !isspace((unsigned char)*s) &&
               *s != '|' && *s != '<' && *s != '>') {
            if (*s == '\'') {                      /* guillemets simples */
                s++;
                while (*s && *s != '\'')
                    put_char(word, &len, sizeof word, *s++);
                if (!*s) {
                    fprintf(stderr, "ocsh: guillemet non ferme\n");
                    goto fail;
                }
                s++;
            } else if (*s == '"') {                /* guillemets doubles */
                s++;
                while (*s && *s != '"') {
                    if (*s == '\\' && (s[1] == '"' || s[1] == '\\' || s[1] == '$')) {
                        put_char(word, &len, sizeof word, s[1]);
                        s += 2;
                    } else if (*s == '$') {
                        expand_var(&s, word, &len, sizeof word);
                    } else {
                        put_char(word, &len, sizeof word, *s++);
                    }
                }
                if (!*s) {
                    fprintf(stderr, "ocsh: guillemet non ferme\n");
                    goto fail;
                }
                s++;
            } else if (*s == '\\' && s[1]) {       /* caractere echappe */
                put_char(word, &len, sizeof word, s[1]);
                s += 2;
            } else if (*s == '$') {
                expand_var(&s, word, &len, sizeof word);
            } else {
                put_char(word, &len, sizeof word, *s++);
            }
        }

        word[len] = '\0';
        toks[n].text = strdup(word);
        toks[n++].type = T_WORD;
    }
    return n;

fail:
    free_tokens(toks, n);
    return -1;
}

/* ------------------------------------------------------------------ */
/* Commandes internes                                                 */
/* ------------------------------------------------------------------ */

static int is_assignment(const char *s)
{
    if (!(isalpha((unsigned char)*s) || *s == '_'))
        return 0;
    while (isalnum((unsigned char)*s) || *s == '_')
        s++;
    return *s == '=';
}

static int is_builtin(const Command *c)
{
    static const char *names[] = { "cd", "pwd", "exit", "help", "export", NULL };
    for (int i = 0; names[i]; i++)
        if (!strcmp(c->argv[0], names[i]))
            return 1;
    return c->argc == 1 && is_assignment(c->argv[0]);
}

static void set_var(const char *assignment)
{
    char *copy = strdup(assignment);
    char *eq = strchr(copy, '=');
    *eq = '\0';
    setenv(copy, eq + 1, 1);
    free(copy);
}

/* Retourne le statut, ou -1 si ce n'est pas une commande interne. */
static int run_builtin(Command *c, int in_child)
{
    char **av = c->argv;
    int ac = c->argc;

    if (!strcmp(av[0], "exit")) {
        int code = (ac > 1 ? atoi(av[1]) : last_status) & 0xFF;
        if (!in_child) {
            fflush(stdout);
            exit(code);
        }
        return code;
    }

    if (!strcmp(av[0], "cd")) {
        const char *dir;
        char old[PATH_MAX], cur[PATH_MAX];

        if (ac > 2) {
            fprintf(stderr, "cd: trop d'arguments\n");
            return 1;
        }
        dir = (ac == 2) ? av[1] : getenv("HOME");
        if (dir && !strcmp(dir, "-")) {
            dir = getenv("OLDPWD");
            if (dir)
                printf("%s\n", dir);
        }
        if (!dir) {
            fprintf(stderr, "cd: repertoire non defini\n");
            return 1;
        }
        if (!getcwd(old, sizeof old))
            old[0] = '\0';
        if (chdir(dir) != 0) {
            fprintf(stderr, "cd: %s: %s\n", dir, strerror(errno));
            return 1;
        }
        if (old[0])
            setenv("OLDPWD", old, 1);
        if (getcwd(cur, sizeof cur))
            setenv("PWD", cur, 1);
        return 0;
    }

    if (!strcmp(av[0], "pwd")) {
        char cur[PATH_MAX];
        if (!getcwd(cur, sizeof cur)) {
            perror("pwd");
            return 1;
        }
        printf("%s\n", cur);
        return 0;
    }

    if (!strcmp(av[0], "help")) {
        printf("OCSH - mini-shell\n"
               "Commandes internes : cd [dir], pwd, exit [code], help, export NOM=valeur, NOM=valeur\n"
               "Redirections       : cmd < in   cmd > out   cmd >> out\n"
               "Tubes              : cmd1 | cmd2\n"
               "Sequences          : cmd1 ; cmd2\n"
               "Scripts (1 ligne)  : if c; then a; else b; fi\n"
               "                     for x in 1 2 3; do cmd $x; done\n"
               "                     while c; do cmd; done\n"
               "Variables          : $NOM  ${NOM}  $?\n");
        return 0;
    }

    if (!strcmp(av[0], "export")) {
        for (int i = 1; i < ac; i++)
            if (is_assignment(av[i]))
                set_var(av[i]);
        return 0;
    }

    if (ac == 1 && is_assignment(av[0])) {
        set_var(av[0]);
        return 0;
    }

    return -1;
}

/* ------------------------------------------------------------------ */
/* Execution d'une commande / d'un tube                               */
/* ------------------------------------------------------------------ */

static int apply_redirs(const Command *c)
{
    if (c->in_file) {
        int fd = open(c->in_file, O_RDONLY);
        if (fd < 0) {
            fprintf(stderr, "ocsh: %s: %s\n", c->in_file, strerror(errno));
            return -1;
        }
        dup2(fd, STDIN_FILENO);
        close(fd);
    }
    if (c->out_file) {
        int flags = O_WRONLY | O_CREAT | (c->append ? O_APPEND : O_TRUNC);
        int fd = open(c->out_file, flags, 0644);
        if (fd < 0) {
            fprintf(stderr, "ocsh: %s: %s\n", c->out_file, strerror(errno));
            return -1;
        }
        dup2(fd, STDOUT_FILENO);
        close(fd);
    }
    return 0;
}

static void exec_command(Command *c) __attribute__((noreturn));
static void exec_command(Command *c)
{
    int st, err;

    if (apply_redirs(c) < 0)
        _exit(1);

    st = run_builtin(c, 1);
    if (st >= 0) {
        fflush(stdout);
        _exit(st);
    }

    execvp(c->argv[0], c->argv);
    err = errno;
    if (err == ENOENT)
        fprintf(stderr, "ocsh: %s: commande introuvable\n", c->argv[0]);
    else
        fprintf(stderr, "ocsh: %s: %s\n", c->argv[0], strerror(err));
    _exit(err == ENOENT ? 127 : 126);
}

static int wait_for(pid_t pid)
{
    int st;

    while (waitpid(pid, &st, 0) < 0) {
        if (errno != EINTR)
            return 1;
    }
    if (WIFEXITED(st))
        return WEXITSTATUS(st);
    if (WIFSIGNALED(st)) {
        int sig = WTERMSIG(st);
        if (sig == SIGINT) {
            interrupted = 1;
            fputc('\n', stderr);
        } else {
            fprintf(stderr, "%s\n", strsignal(sig));
        }
        return 128 + sig;
    }
    return 1;
}

/* Lance n commandes reliees par des tubes. */
static int run_children(Command *cmds, int n)
{
    int fds[MAX_CMDS][2];
    pid_t pids[MAX_CMDS];
    int forked = 0, status = 1;

    for (int i = 0; i < n - 1; i++) {
        if (pipe(fds[i]) < 0) {
            perror("ocsh: pipe");
            for (int j = 0; j < i; j++) {
                close(fds[j][0]);
                close(fds[j][1]);
            }
            return 1;
        }
    }

    fflush(NULL);   /* evite de dupliquer des tampons dans les fils */

    for (int i = 0; i < n; i++) {
        pid_t pid = fork();
        if (pid < 0) {
            perror("ocsh: fork");
            break;
        }
        if (pid == 0) {
            signal(SIGINT, SIG_DFL);
            if (i > 0)
                dup2(fds[i - 1][0], STDIN_FILENO);
            if (i < n - 1)
                dup2(fds[i][1], STDOUT_FILENO);
            for (int j = 0; j < n - 1; j++) {
                close(fds[j][0]);
                close(fds[j][1]);
            }
            exec_command(&cmds[i]);
        }
        pids[forked++] = pid;
    }

    for (int j = 0; j < n - 1; j++) {
        close(fds[j][0]);
        close(fds[j][1]);
    }
    for (int i = 0; i < forked; i++)
        status = wait_for(pids[i]);
    return status;
}

/* Execute un segment simple : une commande ou un tube. */
static int run_pipeline(const char *seg)
{
    Token toks[MAX_TOKENS];
    Command cmds[MAX_CMDS];
    int n, last = 0, status = 0;

    n = tokenize(seg, toks, MAX_TOKENS);
    if (n < 0)
        return 1;
    if (n == 0)
        return 0;

    memset(cmds, 0, sizeof cmds);

    for (int i = 0; i < n; i++) {
        Command *c = &cmds[last];
        switch (toks[i].type) {
        case T_WORD:
            if (c->argc >= MAX_ARGS - 1) {
                fprintf(stderr, "ocsh: trop d'arguments\n");
                status = 1;
                goto out;
            }
            c->argv[c->argc++] = toks[i].text;
            break;
        case T_PIPE:
            if (c->argc == 0 || last + 1 >= MAX_CMDS)
                goto syntax;
            last++;
            break;
        default: {
            if (i + 1 >= n || toks[i + 1].type != T_WORD)
                goto syntax;
            char *file = toks[i + 1].text;
            if (toks[i].type == T_IN) {
                c->in_file = file;
            } else {
                c->out_file = file;
                c->append = (toks[i].type == T_APPEND);
            }
            i++;
            break;
        }
        }
    }
    if (cmds[last].argc == 0)
        goto syntax;

    if (last == 0 && is_builtin(&cmds[0])) {
        /* commande interne seule : executee dans le shell lui-meme */
        int sin = dup(STDIN_FILENO), sout = dup(STDOUT_FILENO);
        if (apply_redirs(&cmds[0]) < 0)
            status = 1;
        else
            status = run_builtin(&cmds[0], 0);
        fflush(stdout);
        dup2(sin, STDIN_FILENO);
        dup2(sout, STDOUT_FILENO);
        close(sin);
        close(sout);
    } else {
        status = run_children(cmds, last + 1);
    }
    goto out;

syntax:
    fprintf(stderr, "ocsh: erreur de syntaxe\n");
    status = 2;
out:
    free_tokens(toks, n);
    return status;
}

/* ------------------------------------------------------------------ */
/* Scripts sur une ligne : if / for / while                           */
/* ------------------------------------------------------------------ */

static char *trim(char *s)
{
    char *e;
    while (isspace((unsigned char)*s))
        s++;
    e = s + strlen(s);
    while (e > s && isspace((unsigned char)e[-1]))
        *--e = '\0';
    return s;
}

static int starts_kw(const char *p, const char *kw)
{
    size_t l = strlen(kw);
    return strncmp(p, kw, l) == 0 && (p[l] == '\0' || isspace((unsigned char)p[l]));
}

static int is_keyword(const char *s)
{
    static const char *kws[] = { "if", "then", "else", "fi", "while", "do", "done", NULL };
    for (int i = 0; kws[i]; i++)
        if (!strcmp(s, kws[i]))
            return 1;
    return 0;
}

/* Decoupe la ligne sur les ';' (hors guillemets), retire les
 * commentaires, puis isole les mots-cles dans leurs propres segments. */
static int split_segments(char *line, char **segs, int max)
{
    char *pieces[MAX_SEGS];
    int np = 0, ns = 0;
    char *start = line, *p;
    char q = 0;
    static const char *kws[] = { "if", "while", "then", "else", "do", "fi", "done", NULL };

#define ADD_PIECE(s) do {                                           \
        if (np >= MAX_SEGS) {                                       \
            fprintf(stderr, "ocsh: ligne trop longue\n");           \
            return -1;                                              \
        }                                                           \
        pieces[np++] = (s);                                         \
    } while (0)

    for (p = line;; p++) {
        if (*p == '\0') {
            if (q) {
                fprintf(stderr, "ocsh: guillemet non ferme\n");
                return -1;
            }
            ADD_PIECE(start);
            break;
        }
        if (q) {
            if (*p == q)
                q = 0;
            continue;
        }
        if (*p == '\'' || *p == '"') {
            q = *p;
            continue;
        }
        if (*p == '\\' && p[1]) {
            p++;
            continue;
        }
        if (*p == '#' && (p == line || isspace((unsigned char)p[-1]))) {
            *p = '\0';
            ADD_PIECE(start);
            break;
        }
        if (*p == ';') {
            *p = '\0';
            ADD_PIECE(start);
            start = p + 1;
        }
    }
#undef ADD_PIECE

    for (int i = 0; i < np; i++) {
        char *s = trim(pieces[i]);
        for (;;) {
            const char *kw = NULL;
            for (int k = 0; kws[k]; k++) {
                if (starts_kw(s, kws[k])) {
                    kw = kws[k];
                    break;
                }
            }
            if (!kw)
                break;
            if (ns >= max) {
                fprintf(stderr, "ocsh: ligne trop longue\n");
                return -1;
            }
            segs[ns++] = (char *)kw;
            s += strlen(kw);
            while (isspace((unsigned char)*s))
                s++;
        }
        if (*s) {
            if (ns >= max) {
                fprintf(stderr, "ocsh: ligne trop longue\n");
                return -1;
            }
            segs[ns++] = s;
        }
    }
    return ns;
}

static int syntax_error(const char *near)
{
    fprintf(stderr, "ocsh: erreur de syntaxe pres de '%s'\n", near);
    return last_status = 2;
}

/* Trouve le "done" correspondant ; *do_idx recoit le "do" associe. */
static int find_done(char **segs, int from, int b, int *do_idx)
{
    int depth = 0;
    *do_idx = -1;
    for (int j = from; j < b; j++) {
        if (!strcmp(segs[j], "while") || starts_kw(segs[j], "for")) {
            depth++;
        } else if (!strcmp(segs[j], "done")) {
            if (depth == 0)
                return j;
            depth--;
        } else if (depth == 0 && !strcmp(segs[j], "do") && *do_idx < 0) {
            *do_idx = j;
        }
    }
    return -1;
}

static int valid_name(const char *s)
{
    if (!(isalpha((unsigned char)*s) || *s == '_'))
        return 0;
    for (; *s; s++)
        if (!(isalnum((unsigned char)*s) || *s == '_'))
            return 0;
    return 1;
}

static int run_for(char **segs, int i, int b, int *next)
{
    Token toks[MAX_TOKENS];
    int d, dn, n, first = 3, st = 0;

    dn = find_done(segs, i + 1, b, &d);
    if (dn < 0 || d < 0)
        return syntax_error("for");

    n = tokenize(segs[i], toks, MAX_TOKENS);
    if (n < 0)
        return last_status = 1;

    for (int k = 0; k < n; k++) {
        if (toks[k].type != T_WORD) {
            free_tokens(toks, n);
            return syntax_error("for");
        }
    }
    if (n < 2 || !valid_name(toks[1].text) || (n > 2 && strcmp(toks[2].text, "in") != 0)) {
        free_tokens(toks, n);
        return syntax_error("for");
    }
    if (n <= 2)
        first = n;

    for (int k = first; k < n && !interrupted; k++) {
        setenv(toks[1].text, toks[k].text, 1);
        st = run_segs(segs, d + 1, dn);
    }
    free_tokens(toks, n);
    *next = dn + 1;
    return last_status = st;
}

static int run_segs(char **segs, int a, int b)
{
    int i = a;

    while (i < b) {
        const char *s = segs[i];

        if (interrupted)
            return last_status = 130;

        if (!strcmp(s, "if")) {
            int depth = 0, t = -1, e = -1, f = -1;
            for (int j = i + 1; j < b; j++) {
                if (!strcmp(segs[j], "if")) {
                    depth++;
                } else if (!strcmp(segs[j], "fi")) {
                    if (depth == 0) { f = j; break; }
                    depth--;
                } else if (depth == 0 && !strcmp(segs[j], "then") && t < 0) {
                    t = j;
                } else if (depth == 0 && !strcmp(segs[j], "else") && e < 0) {
                    e = j;
                }
            }
            if (t < 0 || f < 0 || (e >= 0 && e < t))
                return syntax_error("if");

            run_segs(segs, i + 1, t);                    /* condition */
            if (last_status == 0)
                run_segs(segs, t + 1, e < 0 ? f : e);    /* then */
            else if (e >= 0)
                run_segs(segs, e + 1, f);                /* else */
            else
                last_status = 0;
            i = f + 1;

        } else if (!strcmp(s, "while")) {
            int d, dn = find_done(segs, i + 1, b, &d);
            int body = 0;
            if (dn < 0 || d < 0)
                return syntax_error("while");
            while (!interrupted) {
                run_segs(segs, i + 1, d);                /* condition */
                if (last_status != 0)
                    break;
                body = run_segs(segs, d + 1, dn);        /* corps */
            }
            last_status = interrupted ? 130 : body;
            i = dn + 1;

        } else if (starts_kw(s, "for")) {
            int next = 0;
            if (run_for(segs, i, b, &next) == 2 && next == 0)
                return last_status;
            i = next;

        } else if (is_keyword(s)) {
            return syntax_error(s);

        } else {
            last_status = run_pipeline(segs[i]);
            i++;
        }
    }
    return last_status;
}

static void run_line(char *line)
{
    char *segs[MAX_SEGS];
    int n = split_segments(line, segs, MAX_SEGS);

    if (n < 0) {
        last_status = 2;
        return;
    }
    if (n > 0)
        run_segs(segs, 0, n);
}

/* ------------------------------------------------------------------ */
/* Programme principal                                                */
/* ------------------------------------------------------------------ */

int main(void)
{
    struct sigaction sa;
    char line[MAX_LINE];
    int tty = isatty(STDIN_FILENO);

    /* Ctrl-C ne tue pas le shell ; fgets est interrompu (pas de SA_RESTART) */
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_sigint;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, NULL);

    for (;;) {
        interrupted = 0;
        if (tty)
            print_prompt();

        errno = 0;
        if (!fgets(line, sizeof line, stdin)) {
            if (ferror(stdin) && errno == EINTR) {
                clearerr(stdin);
                putchar('\n');
                continue;
            }
            if (tty)
                printf("exit\n");
            break;
        }
        line[strcspn(line, "\n")] = '\0';
        run_line(line);
    }
    return last_status;
}
