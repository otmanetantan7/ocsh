/* ocsh - Mini-shell en C*/

#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <errno.h>
#include <ctype.h>
#include <limits.h>
#include <stddef.h>

#define LIGNE_MAX 4096
#define MOT_MAX 256
#define HIST_MAX 200
#define VAR_MAX 128
#define ARGS_MAX 128
#define PIPE_MAX 32

static char *historique[HIST_MAX];
static int nb_historique = 0;
static char *noms_vars[VAR_MAX];
static char *vals_vars[VAR_MAX];
static int nb_vars = 0;
static pid_t derniers_bg = 0;
static int dernier_statut = 0;
static volatile sig_atomic_t interrompu = 0;
static pid_t processus_bg[128];
static int nb_bg = 0;
static int mode_interactif = 0;
static char repertoire_depart[PATH_MAX];

static void liberer_mots(char **mots, int n) {
    for (int i = 0; i < n; i++) free(mots[i]);
}

static void ajouter_historique(const char *ligne) {
    if (!ligne || !*ligne) return;
    if (nb_historique == HIST_MAX) {
        free(historique[0]);
        memmove(historique, historique + 1, sizeof(char *) * (HIST_MAX - 1));
        nb_historique--;
    }
    historique[nb_historique++] = strdup(ligne);
}

static const char *lire_variable(const char *nom) {
    if (strcmp(nom, "?") == 0) {
        static char statut[32];
        snprintf(statut, sizeof statut, "%d", dernier_statut);
        return statut;
    }
    if (strcmp(nom, "!") == 0) {
        static char pid[32];
        snprintf(pid, sizeof pid, "%ld", (long)derniers_bg);
        return pid;
    }
    for (int i = 0; i < nb_vars; i++)
        if (strcmp(noms_vars[i], nom) == 0) return vals_vars[i];
    const char *v = getenv(nom);
    return v ? v : "";
}

static void definir_variable(const char *nom, const char *valeur) {
    if (!nom || !*nom) return;
    for (int i = 0; i < nb_vars; i++) {
        if (strcmp(noms_vars[i], nom) == 0) {
            free(vals_vars[i]);
            vals_vars[i] = strdup(valeur ? valeur : "");
            setenv(nom, valeur ? valeur : "", 1);
            return;
        }
    }
    if (nb_vars < VAR_MAX) {
        noms_vars[nb_vars] = strdup(nom);
        vals_vars[nb_vars] = strdup(valeur ? valeur : "");
        nb_vars++;
    }
    setenv(nom, valeur ? valeur : "", 1);
}

static void gestion_sigint(int sig) {
    (void)sig;
    interrompu = 1;
    if (mode_interactif) {
        write(STDOUT_FILENO, "\n", 1);
    }
}

static void nettoyer_bg(void) {
    int statut;
    for (int i = 0; i < nb_bg;) {
        pid_t p = waitpid(processus_bg[i], &statut, WNOHANG);
        if (p > 0 || (p < 0 && errno == ECHILD)) {
            memmove(&processus_bg[i], &processus_bg[i + 1],
                    sizeof(pid_t) * (size_t)(nb_bg - i - 1));
            nb_bg--;
        } else i++;
    }
}

static void gestion_sigchld(int sig) {
    (void)sig;
    /* Le nettoyage est effectue dans la boucle principale pour eviter
       d'appeler des fonctions non async-signal-safe dans le handler. */
}

static int ajouter_bg(pid_t p) {
    if (nb_bg < (int)(sizeof processus_bg / sizeof processus_bg[0])) {
        processus_bg[nb_bg++] = p;
        derniers_bg = p;
        return 1;
    }
    return 0;
}

/* Expansion des variables $NOM, ${NOM}, $?, $! et des substitutions simples
   $(commande) et `commande`. */
static char *executer_capture(const char *commande);

static char *developper(const char *src) {
    size_t cap = strlen(src) * 4 + 256, n = 0;
    char *out = calloc(cap, 1);
    int simple = 0, double_quote = 0;

    for (size_t i = 0; src[i];) {
        char c = src[i];
        if (c == '\'' && !double_quote) { simple = !simple; i++; continue; }
        if (c == '"' && !simple) { double_quote = !double_quote; i++; continue; }

        if (c == '$' && !simple) {
            if (src[i + 1] == '(') {
                size_t debut = i + 2, j = debut;
                int prof = 1;
                while (src[j] && prof) {
                    if (src[j] == '(') prof++;
                    else if (src[j] == ')') prof--;
                    if (prof) j++;
                }
                if (prof == 0) {
                    char *cmd = strndup(src + debut, j - debut);
                    char *res = executer_capture(cmd);
                    free(cmd);
                    size_t r = strlen(res);
                    while (n + r + 1 > cap) { cap *= 2; out = realloc(out, cap); }
                    memcpy(out + n, res, r); n += r;
                    free(res); i = j + 1; continue;
                }
            }
            if (src[i + 1] == '{') {
                size_t j = i + 2;
                while (src[j] && src[j] != '}') j++;
                if (src[j] == '}') {
                    char *nom = strndup(src + i + 2, j - i - 2);
                    const char *v = lire_variable(nom);
                    size_t r = strlen(v);
                    while (n + r + 1 > cap) { cap *= 2; out = realloc(out, cap); }
                    memcpy(out + n, v, r); n += r;
                    free(nom); i = j + 1; continue;
                }
            }
            if (src[i + 1] == '?' || src[i + 1] == '!') {
                char nom[2] = {src[i + 1], 0};
                const char *v = lire_variable(nom);
                size_t r = strlen(v);
                while (n + r + 1 > cap) { cap *= 2; out = realloc(out, cap); }
                memcpy(out + n, v, r); n += r; i += 2; continue;
            }
            if (isalpha((unsigned char)src[i + 1]) || src[i + 1] == '_') {
                size_t j = i + 1;
                while (isalnum((unsigned char)src[j]) || src[j] == '_') j++;
                char *nom = strndup(src + i + 1, j - i - 1);
                const char *v = lire_variable(nom);
                size_t r = strlen(v);
                while (n + r + 1 > cap) { cap *= 2; out = realloc(out, cap); }
                memcpy(out + n, v, r); n += r;
                free(nom); i = j; continue;
            }
        }
        if (c == '`' && !simple) {
            size_t j = i + 1;
            while (src[j] && src[j] != '`') j++;
            if (src[j] == '`') {
                char *cmd = strndup(src + i + 1, j - i - 1);
                char *res = executer_capture(cmd);
                free(cmd);
                size_t r = strlen(res);
                while (n + r + 1 > cap) { cap *= 2; out = realloc(out, cap); }
                memcpy(out + n, res, r); n += r;
                free(res); i = j + 1; continue;
            }
        }
        if (n + 2 > cap) { cap *= 2; out = realloc(out, cap); }
        out[n++] = c;
        i++;
    }
    out[n] = '\0';
    return out;
}

/* Decoupe en mots en respectant les guillemets et les operateurs. */
static int decouper(const char *ligne, char **mots, int max) {
    int n = 0;
    size_t i = 0, len = strlen(ligne);
    while (i < len && n < max) {
        while (i < len && isspace((unsigned char)ligne[i])) i++;
        if (i >= len) break;

        if (ligne[i] == ';' || ligne[i] == '&' || ligne[i] == '<' ||
            ligne[i] == '>' || (ligne[i] == '-' && ligne[i + 1] == '>')) {
            if (ligne[i] == '-' && ligne[i + 1] == '>') {
                mots[n++] = strdup("->"); i += 2;
            } else if (ligne[i] == '>' && ligne[i + 1] == '>') {
                mots[n++] = strdup(">>"); i += 2;
            } else {
                char op[2] = {ligne[i++], 0};
                mots[n++] = strdup(op);
            }
            continue;
        }

        char tampon[LIGNE_MAX];
        size_t k = 0;
        int sq = 0, dq = 0;
        while (i < len) {
            char c = ligne[i];
            if (c == '\'' && !dq) { sq = !sq; i++; continue; }
            if (c == '"' && !sq) { dq = !dq; i++; continue; }
            if (!sq && !dq && (isspace((unsigned char)c) || c == ';' ||
                c == '&' || c == '<' || c == '>' ||
                (c == '-' && ligne[i + 1] == '>'))) break;
            if (c == '\\' && ligne[i + 1]) i++;
            if (k + 1 < sizeof tampon) tampon[k++] = ligne[i];
            i++;
        }
        tampon[k] = '\0';
        if (k) mots[n++] = strdup(tampon);
        else if (i < len) i++;
    }
    return n;
}

static int est_builtin(const char *c) {
    const char *b[] = {"go","quit","path","say","info","past","osinfo","export",NULL};
    for (int i = 0; b[i]; i++) if (!strcmp(c,b[i])) return 1;
    return 0;
}

static int builtin(char **a) {
    if (!a[0]) return 0;
    if (!strcmp(a[0], "say")) {
        for (int i = 1; a[i]; i++) printf("%s%s", a[i], a[i+1] ? " " : "");
        putchar('\n'); return 0;
    }
    if (!strcmp(a[0], "path")) {
        /* Dans ocsh, path est l'equivalent de pwd (voir le sujet). */
        char cwd[PATH_MAX];
        if (getcwd(cwd, sizeof cwd) == NULL) {
            perror("path");
            return 1;
        }
        puts(cwd);
        return 0;
    }
    if (!strcmp(a[0], "past")) {
        for (int i = 0; i < nb_historique; i++)
            printf("%d  %s\n", i + 1, historique[i]);
        return 0;
    }
    if (!strcmp(a[0], "info")) {
        puts("ocsh : mini-shell pedagogique en C");
        return 0;
    }
    if (!strcmp(a[0], "osinfo")) {
        puts("Systemes d’Exploitation -- UIR/ESIN");
        return 0;
    }
    if (!strcmp(a[0], "export")) {
        if (!a[1]) {
            extern char **environ;
            for (char **e = environ; *e; e++) puts(*e);
        } else {
            char *eq = strchr(a[1], '=');
            if (eq) {
                *eq = '\0';
                definir_variable(a[1], eq + 1);
            } else {
                const char *v = lire_variable(a[1]);
                setenv(a[1], v, 1);
            }
        }
        return 0;
    }
    return -1;
}

static void remplacer_alias(char **a) {
    struct Alias { const char *court, *complet; };
    static const struct Alias t[] = {
        {"list","ls"},{"show","cat"},{"copy","cp"},{"move","mv"},
        {"del","rm"},{"newdir","mkdir"},{"newfile","touch"},{NULL,NULL}
    };
    for (int i = 0; t[i].court; i++) {
        if (!strcmp(a[0], t[i].court)) {
            free(a[0]); a[0] = strdup(t[i].complet); return;
        }
    }
}

/* Configure un processus enfant avant l'execution d'une commande. */
static void preparer_enfant(void) {
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = SIG_DFL;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGCHLD, &sa, NULL);
}

static void executer_dans_enfant(char **args) {
    if (!args || !args[0]) _exit(0);
    preparer_enfant();
    remplacer_alias(args);
    if (est_builtin(args[0])) {
        int code = builtin(args);
        fflush(NULL); /* important avant _exit(), surtout avec une redirection */
        _exit(code < 0 ? 1 : code);
    }
    execvp(args[0], args);
    fprintf(stderr, "ocsh: commande introuvable: %s\n", args[0]);
    _exit(errno == ENOENT ? 127 : 126);
}

static int executer_commande(char **args, int entree, int sortie, int erreur) {
    if (!args || !args[0]) return 0;
    pid_t pid = fork();
    if (pid < 0) { perror("fork"); return 1; }
    if (pid == 0) {
        preparer_enfant();
        if (entree != STDIN_FILENO && dup2(entree, STDIN_FILENO) < 0) {
            perror("dup2 stdin"); _exit(1);
        }
        if (sortie != STDOUT_FILENO && dup2(sortie, STDOUT_FILENO) < 0) {
            perror("dup2 stdout"); _exit(1);
        }
        if (erreur != STDERR_FILENO && dup2(erreur, STDERR_FILENO) < 0) {
            perror("dup2 stderr"); _exit(1);
        }
        if (entree > STDERR_FILENO) close(entree);
        if (sortie > STDERR_FILENO && sortie != entree) close(sortie);
        if (erreur > STDERR_FILENO && erreur != entree && erreur != sortie) close(erreur);
        executer_dans_enfant(args);
    }
    int statut = 0;
    while (waitpid(pid, &statut, 0) < 0) {
        if (errno == EINTR) continue;
        perror("waitpid");
        return 1;
    }
    if (WIFEXITED(statut)) return WEXITSTATUS(statut);
    if (WIFSIGNALED(statut)) return 128 + WTERMSIG(statut);
    return 1;
}

/* Execute une liste de commandes reliees par ->, avec redirections et &. */
static int executer_pipeline(char **m, int debut, int fin) {
    if (debut >= fin) return 0;
    int fond = 0;
    if (!strcmp(m[fin - 1], "&")) { fond = 1; fin--; }
    if (debut >= fin) return 0;

    char *segments[PIPE_MAX][ARGS_MAX];
    int nb_seg = 1, nb_arg = 0;
    int entree = -1, sortie = -1;
    int fichiers[2] = {-1, -1};

    for (int i = debut; i < fin; i++) {
        if (!strcmp(m[i], "->")) {
            if (nb_arg == 0) {
                fprintf(stderr, "ocsh: commande manquante avant ->\n");
                goto erreur_syntaxe;
            }
            segments[nb_seg - 1][nb_arg] = NULL;
            if (nb_seg >= PIPE_MAX) {
                fprintf(stderr, "ocsh: pipeline trop long\n");
                goto erreur_syntaxe;
            }
            nb_seg++;
            nb_arg = 0;
        } else if (!strcmp(m[i], ">") || !strcmp(m[i], ">>") || !strcmp(m[i], "<")) {
            if (i + 1 >= fin || !strcmp(m[i + 1], "->") ||
                !strcmp(m[i + 1], ">") || !strcmp(m[i + 1], ">>") ||
                !strcmp(m[i + 1], "<")) {
                fprintf(stderr, "ocsh: nom de fichier manquant\n");
                goto erreur_syntaxe;
            }
            const char *op = m[i];
            const char *nom = m[++i];
            if (!strcmp(op, "<")) {
                if (fichiers[0] >= 0) close(fichiers[0]);
                fichiers[0] = open(nom, O_RDONLY);
                if (fichiers[0] < 0) { perror(nom); goto erreur; }
                entree = fichiers[0];
            } else {
                int flags = O_CREAT | O_WRONLY |
                    (!strcmp(op, ">>") ? O_APPEND : O_TRUNC);
                if (fichiers[1] >= 0) close(fichiers[1]);
                fichiers[1] = open(nom, flags, 0644);
                if (fichiers[1] < 0) { perror(nom); goto erreur; }
                sortie = fichiers[1];
            }
        } else if (nb_arg < ARGS_MAX - 1) {
            segments[nb_seg - 1][nb_arg++] = m[i];
        }
    }
    if (nb_arg == 0) {
        fprintf(stderr, "ocsh: commande manquante\n");
        goto erreur_syntaxe;
    }
    segments[nb_seg - 1][nb_arg] = NULL;

    /* Les builtins qui modifient le shell doivent tourner dans le parent. */
    if (nb_seg == 1 && !fond) {
        char **a = segments[0];
        if (!strcmp(a[0], "go")) {
            const char *dest = a[1] ? a[1] : getenv("HOME");
            if (!dest) dest = repertoire_depart;
            if (chdir(dest) < 0) { perror("go"); dernier_statut = 1; }
            else dernier_statut = 0;
        } else if (!strcmp(a[0], "quit")) {
            if (fichiers[0] >= 0) close(fichiers[0]);
            if (fichiers[1] >= 0) close(fichiers[1]);
            exit(a[1] ? atoi(a[1]) : 0);
        } else if (strchr(a[0], '=') && !strchr(a[0], '/')) {
            char *eq = strchr(a[0], '=');
            *eq = '\0';
            definir_variable(a[0], eq + 1);
            dernier_statut = 0;
        } else if (est_builtin(a[0])) {
            int sauvegarde_in = -1, sauvegarde_out = -1;
            fflush(stdout);
            if (entree >= 0) {
                sauvegarde_in = dup(STDIN_FILENO);
                if (sauvegarde_in < 0 || dup2(entree, STDIN_FILENO) < 0) {
                    perror("dup2 stdin"); dernier_statut = 1; goto restaurer;
                }
            }
            if (sortie >= 0) {
                sauvegarde_out = dup(STDOUT_FILENO);
                if (sauvegarde_out < 0 || dup2(sortie, STDOUT_FILENO) < 0) {
                    perror("dup2 stdout"); dernier_statut = 1; goto restaurer;
                }
            }
            dernier_statut = builtin(a);
            fflush(stdout);
restaurer:
            if (sauvegarde_in >= 0) { dup2(sauvegarde_in, STDIN_FILENO); close(sauvegarde_in); }
            if (sauvegarde_out >= 0) { dup2(sauvegarde_out, STDOUT_FILENO); close(sauvegarde_out); }
        } else {
            remplacer_alias(a);
            if (fond) {
                pid_t p = fork();
                if (p == 0) {
                    preparer_enfant();
                    if (entree >= 0) dup2(entree, STDIN_FILENO);
                    if (sortie >= 0) dup2(sortie, STDOUT_FILENO);
                    executer_dans_enfant(a);
                } else if (p > 0) {
                    ajouter_bg(p);
                    printf("[%ld]\n", (long)p);
                    dernier_statut = 0;
                } else { perror("fork"); dernier_statut = 1; }
            } else {
                dernier_statut = executer_commande(a,
                    entree >= 0 ? entree : STDIN_FILENO,
                    sortie >= 0 ? sortie : STDOUT_FILENO, STDERR_FILENO);
            }
        }
    } else {
        /* Pipeline : chaque etape peut etre un builtin ou une commande externe. */
        int precedent = -1;
        pid_t pids[PIPE_MAX];
        int nb_lances = 0;
        for (int s = 0; s < nb_seg; s++) {
            int tube[2] = {-1, -1};
            if (s < nb_seg - 1 && pipe(tube) < 0) {
                perror("pipe");
                if (precedent >= 0) close(precedent);
                goto erreur;
            }
            pid_t p = fork();
            if (p == 0) {
                preparer_enfant();
                if (s == 0 && entree >= 0) {
                    if (dup2(entree, STDIN_FILENO) < 0) { perror("dup2"); _exit(1); }
                } else if (precedent >= 0 && dup2(precedent, STDIN_FILENO) < 0) {
                    perror("dup2"); _exit(1);
                }
                if (s == nb_seg - 1 && sortie >= 0) {
                    if (dup2(sortie, STDOUT_FILENO) < 0) { perror("dup2"); _exit(1); }
                } else if (s < nb_seg - 1 && dup2(tube[1], STDOUT_FILENO) < 0) {
                    perror("dup2"); _exit(1);
                }
                if (precedent >= 0) close(precedent);
                if (tube[0] >= 0) close(tube[0]);
                if (tube[1] >= 0) close(tube[1]);
                if (entree >= 0) close(entree);
                if (sortie >= 0) close(sortie);
                executer_dans_enfant(segments[s]);
            }
            if (p < 0) {
                perror("fork");
                if (tube[0] >= 0) close(tube[0]);
                if (tube[1] >= 0) close(tube[1]);
                if (precedent >= 0) close(precedent);
                for (int k = 0; k < nb_lances; k++) waitpid(pids[k], NULL, 0);
                goto erreur;
            }
            pids[nb_lances++] = p;
            if (precedent >= 0) close(precedent);
            if (tube[1] >= 0) close(tube[1]);
            precedent = tube[0];
        }
        if (precedent >= 0) close(precedent);
        if (fond) {
            for (int s = 0; s < nb_lances; s++) ajouter_bg(pids[s]);
            derniers_bg = pids[nb_lances - 1];
            printf("[%ld]\n", (long)derniers_bg);
            dernier_statut = 0;
        } else {
            int st = 0;
            for (int s = 0; s < nb_lances; s++) {
                int x = 0;
                while (waitpid(pids[s], &x, 0) < 0) {
                    if (errno == EINTR) continue;
                    perror("waitpid"); x = 1 << 8; break;
                }
                if (s == nb_lances - 1) st = x;
            }
            dernier_statut = WIFEXITED(st) ? WEXITSTATUS(st) :
                             (WIFSIGNALED(st) ? 128 + WTERMSIG(st) : 1);
        }
    }
    if (fichiers[0] >= 0) close(fichiers[0]);
    if (fichiers[1] >= 0) close(fichiers[1]);
    return dernier_statut;

erreur_syntaxe:
    dernier_statut = 2;
erreur:
    if (fichiers[0] >= 0) close(fichiers[0]);
    if (fichiers[1] >= 0) close(fichiers[1]);
    if (dernier_statut == 0) dernier_statut = 1;
    return dernier_statut;
}

static int executer_ligne(const char *ligne) {
    char *m[MOT_MAX];
    int n = decouper(ligne, m, MOT_MAX);
    if (!n) return 0;
    int debut = 0;
    for (int i = 0; i <= n; i++) {
        if (i == n || !strcmp(m[i], ";")) {
            if (i > debut) {
                char *brut = calloc(LIGNE_MAX,1);
                for (int j=debut;j<i;j++) {
                    if (j>debut) strcat(brut," ");
                    strcat(brut,m[j]);
                }
                char *dev = developper(brut);
                char *mm[MOT_MAX];
                int nn=decouper(dev,mm,MOT_MAX);
                if (nn) {
                    executer_pipeline(mm,0,nn);
                    liberer_mots(mm,nn);
                }
                free(dev); free(brut);
            }
            debut=i+1;
        }
    }
    liberer_mots(m,n);
    return dernier_statut;
}

static char *executer_capture(const char *commande) {
    int tube[2];
    if (pipe(tube) < 0) return strdup("");
    pid_t p=fork();
    if (p==0) {
        close(tube[0]); dup2(tube[1],STDOUT_FILENO); close(tube[1]);
        /* Capture simple : une commande sans interpretation recursive complexe. */
        char *copie=strdup(commande), *args[ARGS_MAX];
        int n=decouper(copie,args,ARGS_MAX);
        if (n) {
            char *argv[ARGS_MAX];
            int k=0;
            for(int i=0;i<n;i++) if(strcmp(args[i],"->") && strcmp(args[i],";")) argv[k++]=args[i];
            argv[k]=NULL;
            if(k) { remplacer_alias(argv); execvp(argv[0],argv); }
        }
        _exit(127);
    }
    close(tube[1]);
    char *res=calloc(LIGNE_MAX,1);
    ssize_t r; size_t total=0;
    while((r=read(tube[0],res+total,LIGNE_MAX-1-total))>0 && total+(size_t)r<LIGNE_MAX-1) total+=(size_t)r;
    close(tube[0]);
    if(p>0) waitpid(p,NULL,0);
    while(total && (res[total-1]=='\n' || res[total-1]=='\r')) res[--total]='\0';
    return res;
}

static void afficher_invite(void) {
    printf("ocsh> ");
    fflush(stdout);
}

/* Interpreteur minimal de scripts : if/for/while sur une seule ligne.
   Formes : if condition ; then commande ; fi
            for v in a b ; do commande ; done
            while condition ; do commande ; done
   Les blocs multilignes ne sont pas pris en charge par cette version. */
static int executer_script_ligne(const char *ligne) {
    if (strncmp(ligne,"if ",3)==0) {
        const char *then=strstr(ligne,"; then ");
        const char *fi=strstr(ligne,"; fi");
        if (then && fi && fi>then) {
            char *cond=strndup(ligne+3,(size_t)(then-(ligne+3)));
            char *cmd=strndup(then+7,(size_t)(fi-(then+7)));
            executer_ligne(cond);
            if (dernier_statut==0) executer_ligne(cmd);
            free(cond); free(cmd); return dernier_statut;
        }
    }
    if (strncmp(ligne,"for ",4)==0) {
        char var[128]={0}, mots[1024]={0};
        const char *in=strstr(ligne," in "), *doit=strstr(ligne,"; do "), *fin=strstr(ligne,"; done");
        if(in && doit && fin && doit>in) {
            size_t vl=(size_t)(in-(ligne+4)); if(vl<sizeof var){memcpy(var,ligne+4,vl);var[vl]=0;}
            size_t ml=(size_t)(doit-(in+4)); if(ml<sizeof mots){memcpy(mots,in+4,ml);mots[ml]=0;}
            char *cmd=strndup(doit+5,(size_t)(fin-(doit+5)));
            char *save=NULL;
            for(char *tok=strtok_r(mots," \t",&save);tok;tok=strtok_r(NULL," \t",&save)){
                definir_variable(var,tok); executer_ligne(cmd);
            }
            free(cmd); return dernier_statut;
        }
    }
    if (strncmp(ligne,"while ",6)==0) {
        const char *doit=strstr(ligne,"; do "), *fin=strstr(ligne,"; done");
        if(doit && fin && fin>doit) {
            char *cond=strndup(ligne+6,(size_t)(doit-(ligne+6)));
            char *cmd=strndup(doit+5,(size_t)(fin-(doit+5)));
            int garde=0;
            while(garde++<1000) { executer_ligne(cond); if(dernier_statut!=0) break; executer_ligne(cmd); }
            free(cond); free(cmd); return dernier_statut;
        }
    }
    return executer_ligne(ligne);
}

static void charger_rc(void) {
    const char *home=getenv("HOME");
    if(!home) return;
    char chemin[PATH_MAX];
    snprintf(chemin,sizeof chemin,"%s/.ocshrc",home);
    FILE *f=fopen(chemin,"r");
    if(!f) return;
    char ligne[LIGNE_MAX];
    while(fgets(ligne,sizeof ligne,f)) {
        ligne[strcspn(ligne,"\n")]=0;
        if(*ligne && ligne[0]!='#') executer_script_ligne(ligne);
    }
    fclose(f);
}

static int executer_fichier(const char *nom) {
    FILE *f=fopen(nom,"r");
    if(!f){perror(nom);return 1;}
    char *ligne=NULL; size_t cap=0; ssize_t n;
    while((n=getline(&ligne,&cap,f))!=-1) {
        while(n>0 && (ligne[n-1]=='\n'||ligne[n-1]=='\r')) ligne[--n]=0;
        if(n && ligne[0]!='#') executer_script_ligne(ligne);
    }
    free(ligne); fclose(f); return dernier_statut;
}

int main(int argc, char **argv) {
    if (!getcwd(repertoire_depart,sizeof repertoire_depart))
        strcpy(repertoire_depart,".");
    mode_interactif = (argc==1 && isatty(STDIN_FILENO));
    struct sigaction sa;
    memset(&sa,0,sizeof sa); sa.sa_handler=gestion_sigint; sigemptyset(&sa.sa_mask);
    sigaction(SIGINT,&sa,NULL);
    memset(&sa,0,sizeof sa); sa.sa_handler=gestion_sigchld; sigemptyset(&sa.sa_mask); sa.sa_flags=SA_RESTART;
    sigaction(SIGCHLD,&sa,NULL);

    if(argc>1) return executer_fichier(argv[1]);
    if(mode_interactif) charger_rc();

    char *ligne=NULL; size_t cap=0; ssize_t n;
    while(1) {
        nettoyer_bg();
        if(mode_interactif) afficher_invite();
        errno = 0;
        n = getline(&ligne, &cap, stdin);
        if (n < 0 && errno == EINTR) {
            clearerr(stdin);
            if (mode_interactif) {
                interrompu = 0;
                continue;
            }
        }
        if(n<0) { if(mode_interactif) putchar('\n'); break; }
        while(n>0 && (ligne[n-1]=='\n'||ligne[n-1]=='\r')) ligne[--n]=0;
        if(!n) continue;
        ajouter_historique(ligne);
        interrompu=0;
        executer_script_ligne(ligne);
    }
    free(ligne);
    for(int i=0;i<nb_historique;i++) free(historique[i]);
    for(int i=0;i<nb_vars;i++){free(noms_vars[i]);free(vals_vars[i]);}
    return dernier_statut;
}
