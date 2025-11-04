// fswatchd.c
#define _XOPEN_SOURCE 700 // X/Open Issue 7 (POSIX.1-2008 + XSI-расширения)
#define _DEFAULT_SOURCE // GNU/bsd фичи
#include <stdio.h>
#include <stdlib.h> 
#include <string.h>
#include <stdarg.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <dirent.h>
#include <errno.h>
#include <signal.h>
#include <syslog.h>
#include <time.h>
#include <limits.h>

#define DEFAULT_CONF "/etc/fswatchd.conf"

static volatile sig_atomic_t g_need_reload = 0;
static volatile sig_atomic_t g_terminate   = 0;

typedef struct FileEntry {
    char *path;
    time_t mtime;
    struct FileEntry *next;
} FileEntry;

typedef struct {
    char   watch_dir[PATH_MAX];
    int    interval;
    char   log_file[PATH_MAX]; // "" если не задан
} Config;

static FILE *log_fp = NULL;

// ----------------- Логирование -----------------
static void log_open_file(const char *path) {
    if (log_fp) { fclose(log_fp); log_fp = NULL; }
    if (path && path[0]) {
        log_fp = fopen(path, "a");
        if (!log_fp) {
            syslog(LOG_ERR, "cannot open log file '%s': %s", path, strerror(errno));
        }
    }
}
static void log_msg(int prio, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsyslog(prio, fmt, ap);
    va_end(ap);

    if (log_fp) {
        va_start(ap, fmt);
        vfprintf(log_fp, fmt, ap);
        fputc('\n', log_fp);
        fflush(log_fp);
        va_end(ap);
    }
}

// ----------------- Управление снимками -----------------
static void free_list(FileEntry *head) {
    while (head) {
        FileEntry *n = head->next;
        free(head->path);
        free(head);
        head = n;
    }
}

static FileEntry* list_find(FileEntry *head, const char *path) {
    for (; head; head = head->next)
        if (strcmp(head->path, path) == 0) return head;
    return NULL;
}

static FileEntry* list_add(FileEntry *head, const char *path, time_t mt) {
    FileEntry *e = (FileEntry*)malloc(sizeof(FileEntry));
    if (!e) return head;
    e->path = strdup(path);
    if (!e->path) { free(e); return head; }
    e->mtime = mt;
    e->next  = head;
    return e;
}

// ----------------- Рекурсивный обход -----------------
static int is_dot_or_dotdot(const char *name) {
    return (name[0]=='.' && (name[1]=='\0' || (name[1]=='.' && name[2]=='\0')));
}

static int scan_dir(const char *root, FileEntry **out_list) {
    DIR *d = opendir(root);
    if (!d) {
        log_msg(LOG_ERR, "opendir('%s') failed: %s", root, strerror(errno));
        return -1;
    }
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (is_dot_or_dotdot(de->d_name)) continue;

        char path[PATH_MAX];
        snprintf(path, sizeof(path), "%s/%s", root, de->d_name);

        struct stat st;
        if (lstat(path, &st) != 0) { // lstat, чтобы не следовать по симлинкам
            log_msg(LOG_WARNING, "lstat('%s') failed: %s", path, strerror(errno));
            continue;
        }

        if (S_ISDIR(st.st_mode)) {
            // Рекурсия в подкаталог
            scan_dir(path, out_list);
        } else if (S_ISREG(st.st_mode)) {
            // Учитываем только обычные файлы
            *out_list = list_add(*out_list, path, st.st_mtime);
        } else {
            // Прочие типы — пропускаем
        }
    }
    closedir(d);
    return 0;
}

// ----------------- Конфиг -----------------
static void trim(char *s) {
    char *p = s;
    while (*p && (*p==' ' || *p=='\t' || *p=='\n' || *p=='\r')) ++p;
    memmove(s, p, strlen(p)+1);
    for (int i = (int)strlen(s)-1; i>=0 && (s[i]==' '||s[i]=='\t'||s[i]=='\n'||s[i]=='\r'); --i) s[i]='\0';
}

static int load_config(const char *path, Config *cfg) {
    // Значения по умолчанию
    cfg->watch_dir[0] = '\0';
    cfg->interval = 5;
    cfg->log_file[0] = '\0';

    FILE *f = fopen(path, "r");
    if (!f) {
        syslog(LOG_ERR, "cannot open config '%s': %s", path, strerror(errno));
        return -1;
    }
    char line[4096];
    while (fgets(line, sizeof(line), f)) {
        trim(line);
        if (!line[0] || line[0]=='#') continue;
        char *eq = strchr(line, '='); // ищем первое вхождение '='
        if (!eq) continue;
        *eq = '\0';
        char *key = line;
        char *val = eq+1;
        trim(key); trim(val);

        if (strcmp(key, "watch_dir")==0) {
            strncpy(cfg->watch_dir, val, sizeof(cfg->watch_dir)-1);
            cfg->watch_dir[sizeof(cfg->watch_dir)-1] = '\0';
        } else if (strcmp(key, "interval")==0) {
            cfg->interval = atoi(val);
            if (cfg->interval < 1) cfg->interval = 1;
        } else if (strcmp(key, "log_file")==0) {
            strncpy(cfg->log_file, val, sizeof(cfg->log_file)-1);
            cfg->log_file[sizeof(cfg->log_file)-1] = '\0';
        }
    }
    fclose(f);

    if (!cfg->watch_dir[0]) {
        syslog(LOG_ERR, "config '%s': watch_dir is required", path);
        return -1;
    }
    return 0;
}

// ----------------- Сигналы -----------------
static void handle_signal(int sig) {
    if (sig == SIGHUP) {
        g_need_reload = 1;
    } else if (sig == SIGTERM) {
        g_terminate = 1;
    }
}

static int install_signals(void) {
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa)); // обнулили всю структуру на всякий случай
    sa.sa_handler = handle_signal;
    sigemptyset(&sa.sa_mask); // ничего не блокируем
    if (sigaction(SIGHUP, &sa, NULL) != 0) return -1;
    if (sigaction(SIGTERM, &sa, NULL) != 0) return -1;
    // Игнорируем SIGPIPE (попытку написать в закрытый pipe/socket/fifo)
    sa.sa_handler = SIG_IGN;
    if (sigaction(SIGPIPE, &sa, NULL) != 0) return -1;
    return 0;
}

// ----------------- Демонизация -----------------
static int daemonize(void) {
    pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid > 0) exit(EXIT_SUCCESS); // Родитель уходит

    if (setsid() < 0) return -1;

    // Второй fork — чтоб точно не стать лидером сессии, привязанным к ТTY
    pid = fork();
    if (pid < 0) return -1;
    if (pid > 0) exit(EXIT_SUCCESS);

    umask(0);
    if (chdir("/") != 0) return -1;

    // Закрываем стандартные дескрипторы
    close(STDIN_FILENO);
    close(STDOUT_FILENO);
    close(STDERR_FILENO);

    // Перенаправим их в /dev/null на всякий случай
    int fd = open("/dev/null", O_RDWR);
    if (fd >= 0) {
        dup2(fd, STDIN_FILENO);
        dup2(fd, STDOUT_FILENO);
        dup2(fd, STDERR_FILENO);
        if (fd > 2) close(fd);
    }
    return 0;
}

// ----------------- Главный цикл -----------------
static void diff_and_log(FileEntry *oldL, FileEntry *newL) {
    // Новые/изменённые
    for (FileEntry *p = newL; p; p = p->next) {
        FileEntry *q = list_find(oldL, p->path);
        if (!q) {
            log_msg(LOG_INFO, "NEW: %s (mtime=%ld)", p->path, (long)p->mtime);
        } else if (q->mtime != p->mtime) {
            log_msg(LOG_INFO, "MODIFIED: %s (old=%ld new=%ld)", p->path, (long)q->mtime, (long)p->mtime);
        }
    }
    // Удалённые
    for (FileEntry *q = oldL; q; q = q->next) {
        if (!list_find(newL, q->path)) {
            log_msg(LOG_INFO, "DELETED: %s (last_mtime=%ld)", q->path, (long)q->mtime);
        }
    }
}

int main(int argc, char **argv) {
    const char *conf_path = DEFAULT_CONF;
    int foreground = 0;

    // Примитивный парсер аргументов: -c путь_к_конфигу, -f (не демонизироваться)
    for (int i=1; i<argc; ++i) {
        if (strcmp(argv[i], "-c")==0 && i+1<argc) {
            conf_path = argv[++i];
        } else if (strcmp(argv[i], "-f")==0) {
            foreground = 1;
        }
    }

    // Определяем абсолютный путь до конфига, чтобы демон мог его корректно прочитать из корня
    char conf_abs[PATH_MAX];
    if (!realpath(conf_path, conf_abs)) {
        fprintf(stderr, "cannot resolve config '%s': %s\n", conf_path, strerror(errno));
        return EXIT_FAILURE;
    }
    conf_path = strdup(conf_abs);

    // Подключим syslog
    openlog("fswatchd", LOG_PID | LOG_NDELAY, LOG_DAEMON);

    // Загрузим конфиг (до демонзации — чтобы ошибки увидеть в консоли при -f)
    Config cfg;
    if (load_config(conf_path, &cfg) != 0) {
        fprintf(stderr, "Failed to load config %s\n", conf_path);
        return EXIT_FAILURE;
    }

    if (!foreground) {
        if (daemonize() != 0) {
            syslog(LOG_ERR, "daemonize failed: %s", strerror(errno));
            return EXIT_FAILURE;
        }
    }

    // После демонзации — открыть файл лога (если задан)
    log_open_file(cfg.log_file);
    log_msg(LOG_INFO, "started: watching '%s' every %d s", cfg.watch_dir, cfg.interval);

    if (install_signals() != 0) {
        log_msg(LOG_ERR, "install_signals failed: %s", strerror(errno));
        return EXIT_FAILURE;
    }

    FileEntry *prev = NULL;

    for (;;) {
        if (g_terminate) {
            log_msg(LOG_INFO, "terminating on SIGTERM");
            break;
        }
        if (g_need_reload) {
            g_need_reload = 0;
            Config newcfg;
            if (load_config(conf_path, &newcfg) == 0) {
                log_msg(LOG_INFO, "reloaded config on SIGHUP");

                // сравнить и вывести, что поменялось
                if (strcmp(newcfg.watch_dir, cfg.watch_dir) != 0) {
                    log_msg(LOG_INFO, "config: watch_dir: '%s' -> '%s'",
                            cfg.watch_dir, newcfg.watch_dir);
                }
                if (newcfg.interval != cfg.interval) {
                    log_msg(LOG_INFO, "config: interval: %d -> %d",
                            cfg.interval, newcfg.interval);
                }
                if (strcmp(newcfg.log_file, cfg.log_file) != 0) {
                    log_msg(LOG_INFO, "config: log_file: '%s' -> '%s'",
                            cfg.log_file[0] ? cfg.log_file : "(none)",
                            newcfg.log_file[0] ? newcfg.log_file : "(none)");
                    // и переоткрываем, как и раньше
                    log_open_file(newcfg.log_file);
                }

                // в конце — обновляем действующий конфиг
                cfg = newcfg;
            } else {
                log_msg(LOG_ERR, "failed to reload config (keeping old settings)");
            }
        }


        FileEntry *curr = NULL;
        if (scan_dir(cfg.watch_dir, &curr) == 0) {
            diff_and_log(prev, curr);
            free_list(prev);
            prev = curr;
        } else {
            free_list(curr);
            // Ошибка сканирования — подождём и попробуем снова
        }

        // Сон с возможностью прервать сигналом
        for (int s=0; s<cfg.interval; ++s) {
            if (g_terminate || g_need_reload) break;
            sleep(1);
        }
    }

    free_list(prev);
    if (log_fp) { fclose(log_fp); log_fp = NULL; }
    closelog();
    return EXIT_SUCCESS;
}
