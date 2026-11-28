#define _POSIX_C_SOURCE 200809L
#ifdef __APPLE__
#define _DARWIN_C_SOURCE
#endif
/* qc-memory: a memory for Claude Code that lives on this computer. `serve` speaks MCP over stdio;
 * the other verbs let the user see and delete what was saved. */
#include "../quietclaude.h"
#include "store.h"
#include "tools.h"
#include "vendor/cJSON.h"

#include <errno.h>
#include <limits.h>
#include <sys/wait.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif

#define LOG_MAX (1024 * 1024)

static const char *const PROTOCOLS[] = { "2025-11-25", "2025-06-18", "2025-03-26", "2024-11-05" };

static const char USAGE[] =
    "usage: qc-memory serve [--store <name>]       MCP server for Claude Code (stdio)\n"
    "       qc-memory search <words> [--limit n]   find memories\n"
    "       qc-memory show <id>                    every field of one memory\n"
    "       qc-memory forget <id> [--yes]          delete one memory\n"
    "       qc-memory stats                        where the store is and what is in it\n"
    "       qc-memory export <file>                every memory to a new JSON file\n"
    "       qc-memory import <file> [--force]      memories from an export (qc-memory or Mnemosyne)\n"
    "       qc-memory setup [--remove] [--yes]     add it to Claude Code (claude mcp add), or take it out\n"
    "Every verb takes --store <name> (default: default). Stores live in ~/.quietclaude/memory/.\n";

/* ---------- paths ---------- */

/* HOME only: a static binary cannot look users up (getpwuid needs glibc's shared libraries). */
static const char *home_dir(void)
{
    const char *home = getenv("HOME");
    return home != NULL && home[0] == '/' ? home : NULL;
}

static int private_dir(const char *path)
{
    if (mkdir(path, 0700) != 0 && errno != EEXIST) {
        return -1;
    }
    struct stat st;
    if (lstat(path, &st) != 0 || !S_ISDIR(st.st_mode) || st.st_uid != getuid()) {
        errno = ENOTDIR;
        return -1;
    }
    if ((st.st_mode & 077) != 0) {
        chmod(path, 0700);
    }
    return 0;
}

static int memory_dir(char *out, size_t cap)
{
    if (home_dir() == NULL) {
        snprintf(out, cap, "~/.quietclaude/memory");
        errno = ENOENT;
        return -1;
    }
    char top[4096];
    snprintf(top, sizeof top, "%s/.quietclaude", home_dir());
    snprintf(out, cap, "%s/memory", top);
    if (private_dir(top) != 0 || private_dir(out) != 0) {
        return -1;
    }
    /* The store opens with SQLITE_OPEN_NOFOLLOW, which refuses a symbolic link anywhere in the
     * path. A home folder may sit behind one (macOS /var is /private/var), so name the folder by
     * its real path; the store file itself must still not be a link. */
    char *real = realpath(out, NULL);
    if (real == NULL) {
        return -1;
    }
    snprintf(out, cap, "%s", real);
    free(real);
    return 0;
}

static int store_name_ok(const char *name)
{
    size_t len = strlen(name);
    return len >= 1 && len <= 32 && name[0] != '-' && strspn(name, "abcdefghijklmnopqrstuvwxyz0123456789-") == len;
}

/* ---------- log (stdout belongs to the protocol) ---------- */

static FILE *g_log;

static void log_open(const char *dir)
{
    char path[4300];
    snprintf(path, sizeof path, "%s/qc-memory.log", dir);
    struct stat st;
    const char *mode = lstat(path, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > LOG_MAX ? "w" : "a";
    mode_t old = umask(077);
    g_log = lstat(path, &st) == 0 && S_ISLNK(st.st_mode) ? NULL : fopen(path, mode);
    umask(old);
}

static void log_line(const char *fmt, ...)
{
    if (g_log == NULL) {
        return;
    }
    char when[32];
    time_t t = time(NULL);
    struct tm tm;
    gmtime_r(&t, &tm);
    strftime(when, sizeof when, "%Y-%m-%dT%H:%M:%SZ", &tm);
    fprintf(g_log, "%s [%ld] ", when, (long)getpid());
    va_list ap;
    va_start(ap, fmt);
    vfprintf(g_log, fmt, ap);
    va_end(ap);
    fputc('\n', g_log);
    fflush(g_log);
}

/* ---------- MCP over stdio: one JSON-RPC message per line ---------- */

static void send_message(cJSON *message)
{
    char *text = cJSON_PrintUnformatted(message);
    if (text != NULL) {
        fputs(text, stdout);
        fputc('\n', stdout);
        fflush(stdout);
        cJSON_free(text);
    }
    cJSON_Delete(message);
}

static cJSON *reply(const cJSON *id)
{
    cJSON *r = cJSON_CreateObject();
    cJSON_AddStringToObject(r, "jsonrpc", "2.0");
    cJSON_AddItemToObject(r, "id", id != NULL ? cJSON_Duplicate(id, 1) : cJSON_CreateNull());
    return r;
}

static void send_error(const cJSON *id, int code, const char *message)
{
    cJSON *r = reply(id);
    cJSON *e = cJSON_AddObjectToObject(r, "error");
    cJSON_AddNumberToObject(e, "code", code);
    cJSON_AddStringToObject(e, "message", message);
    send_message(r);
}

static const char *negotiate(const cJSON *params)
{
    const cJSON *asked = cJSON_GetObjectItemCaseSensitive(params, "protocolVersion");
    for (size_t i = 0; cJSON_IsString(asked) && i < sizeof PROTOCOLS / sizeof PROTOCOLS[0]; i++) {
        if (strcmp(asked->valuestring, PROTOCOLS[i]) == 0) {
            return PROTOCOLS[i];
        }
    }
    return PROTOCOLS[1];
}

static void handle(qc_memory_store *store, const char *open_error, const cJSON *msg)
{
    const cJSON *id = cJSON_GetObjectItemCaseSensitive(msg, "id");
    const cJSON *method = cJSON_GetObjectItemCaseSensitive(msg, "method");
    const cJSON *params = cJSON_GetObjectItemCaseSensitive(msg, "params");
    if (!cJSON_IsString(method)) {
        if (id != NULL) {
            send_error(id, -32600, "not a request");
        }
        return;
    }
    if (id == NULL) {
        return; /* a notification, such as notifications/initialized */
    }
    const char *m = method->valuestring;
    if (strcmp(m, "initialize") == 0) {
        cJSON *r = reply(id);
        cJSON *result = cJSON_AddObjectToObject(r, "result");
        cJSON_AddStringToObject(result, "protocolVersion", negotiate(params));
        cJSON *caps = cJSON_AddObjectToObject(result, "capabilities");
        cJSON *tools = cJSON_AddObjectToObject(caps, "tools");
        cJSON_AddFalseToObject(tools, "listChanged");
        cJSON *info = cJSON_AddObjectToObject(result, "serverInfo");
        cJSON_AddStringToObject(info, "name", "qc-memory");
        cJSON_AddStringToObject(info, "version", QUIETCLAUDE_VERSION);
        cJSON_AddStringToObject(result, "instructions",
                                "Long-term memory stored on this computer. Search it with mnemosyne_recall (keywords) "
                                "at the start of a task; save durable facts with mnemosyne_remember; never save secrets.");
        send_message(r);
    } else if (strcmp(m, "ping") == 0) {
        cJSON *r = reply(id);
        cJSON_AddObjectToObject(r, "result");
        send_message(r);
    } else if (strcmp(m, "tools/list") == 0) {
        cJSON *r = reply(id);
        cJSON *result = cJSON_AddObjectToObject(r, "result");
        cJSON_AddItemToObject(result, "tools", qc_tools_list());
        send_message(r);
    } else if (strcmp(m, "tools/call") == 0) {
        const cJSON *name = cJSON_GetObjectItemCaseSensitive(params, "name");
        if (!cJSON_IsString(name)) {
            send_error(id, -32602, "tools/call needs a tool name");
            return;
        }
        int is_error = 0;
        cJSON *out = NULL;
        if (store == NULL) {
            is_error = 1;
            out = cJSON_CreateObject();
            cJSON_AddStringToObject(out, "status", "error");
            cJSON_AddStringToObject(out, "error", open_error);
        } else {
            out = qc_tool_call(store, name->valuestring, cJSON_GetObjectItemCaseSensitive(params, "arguments"), &is_error);
        }
        if (out == NULL) {
            send_error(id, -32602, "unknown tool");
            return;
        }
        const cJSON *status = cJSON_GetObjectItemCaseSensitive(out, "status");
        log_line("%s %s", name->valuestring, cJSON_IsString(status) ? status->valuestring : "?");
        char *text = cJSON_Print(out);
        cJSON_Delete(out);
        cJSON *r = reply(id);
        cJSON *result = cJSON_AddObjectToObject(r, "result");
        cJSON *content = cJSON_AddArrayToObject(result, "content");
        cJSON *part = cJSON_CreateObject();
        cJSON_AddStringToObject(part, "type", "text");
        cJSON_AddStringToObject(part, "text", text != NULL ? text : "{}");
        cJSON_AddItemToArray(content, part);
        cJSON_AddBoolToObject(result, "isError", is_error);
        cJSON_free(text);
        send_message(r);
    } else {
        send_error(id, -32601, "method not found");
    }
}

static int serve(qc_memory_store *store, const char *open_error)
{
    char *line = NULL;
    size_t cap = 0;
    ssize_t n;
    while ((n = getline(&line, &cap, stdin)) >= 0) {
        while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r')) {
            line[--n] = '\0';
        }
        if (n == 0) {
            continue;
        }
        cJSON *msg = cJSON_Parse(line);
        if (!cJSON_IsObject(msg)) {
            send_error(NULL, -32700, "parse error: one JSON-RPC object per line");
        } else {
            handle(store, open_error, msg);
        }
        cJSON_Delete(msg);
    }
    free(line);
    log_line("stop");
    return 0;
}

/* ---------- command line ---------- */

static void print_row(const qc_memory *m)
{
    char text[81];
    qc_cut_utf8(m->content, 80, text, sizeof text);
    for (char *p = text; *p != '\0'; p++) {
        if (*p == '\n' || *p == '\r' || *p == '\t') {
            *p = ' ';
        }
    }
    printf("%-16s  %.10s  %.2f  %s\n", m->id, m->created_at, m->importance, text);
}

static int cmd_search(qc_memory_store *store, const char *words, int limit)
{
    qc_memory_list found;
    if (qc_store_search(store, words, limit, 0.3, 0.2, &found) != 0) {
        fprintf(stderr, "qc-memory: %s\n", qc_store_error());
        return 1;
    }
    if (found.count == 0) {
        printf("No memories match.\n");
    }
    for (size_t i = 0; i < found.count; i++) {
        print_row(&found.items[i]);
    }
    qc_memory_list_free(&found);
    return 0;
}

static int cmd_show(qc_memory_store *store, const char *id)
{
    qc_memory m;
    int rc = qc_store_get(store, id, &m);
    if (rc != 0) {
        fprintf(stderr, "qc-memory: %s\n", rc > 0 ? "no memory with that id" : qc_store_error());
        return 1;
    }
    printf("id:          %s\ncreated:     %s\nsource:      %s\nimportance:  %.2f\nveracity:    %s\nscope:       %s\n", m.id,
           m.created_at, m.source, m.importance, m.veracity, m.scope);
    printf("valid until: %s\ninvalidated: %s\nreplaced by: %s\nmetadata:    %s\n\n%s\n", m.valid_until ? m.valid_until : "-",
           m.invalidated_at ? m.invalidated_at : "-", m.superseded_by ? m.superseded_by : "-", m.metadata, m.content);
    qc_memory_free(&m);
    return 0;
}

static int ask_yes(const char *question)
{
    FILE *tty = fopen("/dev/tty", "r+");
    if (tty == NULL) {
        return -1;
    }
    fputs(question, tty);
    fflush(tty);
    char answer[16] = "";
    int yes = fgets(answer, sizeof answer, tty) != NULL && (answer[0] == 'y' || answer[0] == 'Y');
    fclose(tty);
    return yes;
}

static int cmd_forget(qc_memory_store *store, const char *id, int yes)
{
    qc_memory m;
    int rc = qc_store_get(store, id, &m);
    if (rc != 0) {
        fprintf(stderr, "qc-memory: %s\n", rc > 0 ? "no memory with that id" : qc_store_error());
        return 1;
    }
    if (!yes) {
        char preview[81];
        qc_cut_utf8(m.content, 80, preview, sizeof preview);
        char question[256];
        snprintf(question, sizeof question, "Forget \"%s\"? [y/N] ", preview);
        int answer = ask_yes(question);
        if (answer < 0) {
            fprintf(stderr, "qc-memory: forget needs --yes when there is no terminal.\n");
            qc_memory_free(&m);
            return 1;
        }
        if (!answer) {
            printf("Nothing deleted.\n");
            qc_memory_free(&m);
            return 0;
        }
    }
    qc_memory_free(&m);
    if (qc_store_forget(store, id) < 0) {
        fprintf(stderr, "qc-memory: %s\n", qc_store_error());
        return 1;
    }
    printf("Forgotten.\n");
    return 0;
}

static int cmd_stats(qc_memory_store *store, const char *path)
{
    qc_store_stats s;
    if (qc_store_stats_get(store, &s) != 0) {
        fprintf(stderr, "qc-memory: %s\n", qc_store_error());
        return 1;
    }
    struct stat st;
    long size = stat(path, &st) == 0 ? (long)st.st_size : 0;
    printf("store:       %s\nsize:        %ld KB\nmemories:    %ld (%ld outdated)\n", path, (size + 1023) / 1024, s.valid,
           s.invalidated);
    printf("oldest:      %s\nnewest:      %s\nschema:      %d\n", s.oldest[0] ? s.oldest : "-", s.newest[0] ? s.newest : "-",
           qc_store_schema_version(store));
    return 0;
}

/* export and import share the MCP tools' code and file format. */
static int cmd_tool(qc_memory_store *store, const char *tool, const char *key, const char *file, int force)
{
    char absolute[4200];
    if (file[0] == '/') {
        snprintf(absolute, sizeof absolute, "%s", file);
    } else {
        char cwd[4096];
        if (getcwd(cwd, sizeof cwd) == NULL) {
            perror("qc-memory: getcwd");
            return 1;
        }
        snprintf(absolute, sizeof absolute, "%s/%s", cwd, file);
    }
    cJSON *args = cJSON_CreateObject();
    cJSON_AddStringToObject(args, key, absolute);
    if (force) {
        cJSON_AddTrueToObject(args, "force");
    }
    int is_error = 0;
    cJSON *out = qc_tool_call(store, tool, args, &is_error);
    cJSON_Delete(args);
    const cJSON *error = cJSON_GetObjectItemCaseSensitive(out, "error");
    if (is_error) {
        fprintf(stderr, "qc-memory: %s\n", cJSON_IsString(error) ? error->valuestring : "failed");
    } else if (strcmp(tool, "mnemosyne_export") == 0) {
        printf("Exported %d memories to %s (mode 600).\n",
               (int)cJSON_GetNumberValue(cJSON_GetObjectItemCaseSensitive(out, "count")), absolute);
    } else {
        printf("Imported %d, skipped %d already there, refused %d that looked like secrets, %d not usable.\n",
               (int)cJSON_GetNumberValue(cJSON_GetObjectItemCaseSensitive(out, "imported")),
               (int)cJSON_GetNumberValue(cJSON_GetObjectItemCaseSensitive(out, "skipped_existing")),
               (int)cJSON_GetNumberValue(cJSON_GetObjectItemCaseSensitive(out, "refused_secrets")),
               (int)cJSON_GetNumberValue(cJSON_GetObjectItemCaseSensitive(out, "invalid")));
    }
    cJSON_Delete(out);
    return is_error ? 1 : 0;
}

/* ---------- setup: register with Claude Code through its own `claude mcp add` ---------- */

static char *self_path(void)
{
#ifdef __APPLE__
    char raw[PATH_MAX];
    uint32_t size = sizeof raw;
    return _NSGetExecutablePath(raw, &size) == 0 ? realpath(raw, NULL) : NULL;
#else
    return realpath("/proc/self/exe", NULL);
#endif
}

static int run_claude(char *const args[])
{
    fflush(stdout);
    pid_t pid = fork();
    if (pid < 0) {
        perror("qc-memory: fork");
        return 1;
    }
    if (pid == 0) {
        execvp(args[0], args);
        fprintf(stderr, "qc-memory: cannot run claude: %s. Is Claude Code installed?\n", strerror(errno));
        _exit(127);
    }
    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
    }
    return WIFEXITED(status) ? WEXITSTATUS(status) : 1;
}

static int cmd_setup(int remove, int yes)
{
    char *self = self_path();
    if (self == NULL) {
        fprintf(stderr, "qc-memory: cannot find where qc-memory itself is installed.\n");
        return 1;
    }
    char *add[] = { "claude", "mcp", "add", "--scope", "user", "qc-memory", "--", self, "serve", NULL };
    char *del[] = { "claude", "mcp", "remove", "--scope", "user", "qc-memory", NULL };
    char *const *args = remove ? del : add;
    printf("This runs Claude Code's own command:\n  ");
    for (int i = 0; args[i] != NULL; i++) {
        printf("%s%s", i > 0 ? " " : "", args[i]);
    }
    printf("\n");
    if (remove) {
        printf("Claude Code then stops starting qc-memory. Your memories stay in ~/.quietclaude/memory.\n");
    } else {
        printf("Claude Code then starts qc-memory in every session, so Claude can save and search memories\n"
               "on this computer (in ~/.quietclaude/memory). Nothing leaves this computer.\n");
    }
    if (!yes) {
        int answer = ask_yes("Go ahead? [y/N] ");
        if (answer < 0) {
            fprintf(stderr, "qc-memory: setup needs --yes when there is no terminal.\n");
            free(self);
            return 1;
        }
        if (!answer) {
            printf("Nothing changed.\n");
            free(self);
            return 0;
        }
    }
    int rc = run_claude(args);
    free(self);
    if (rc != 0) {
        fprintf(stderr, "qc-memory: claude mcp %s did not succeed (exit %d).\n", remove ? "remove" : "add", rc);
        return 1;
    }
    printf(remove ? "Removed from Claude Code.\n"
                  : "Done. In a new Claude Code session, ask Claude to remember something, then ask about it later.\n");
    return 0;
}

int main(int argc, char **argv)
{
    if (argc < 2 || strcmp(argv[1], "help") == 0 || strcmp(argv[1], "--help") == 0 || strcmp(argv[1], "-h") == 0) {
        fputs(USAGE, argc < 2 ? stderr : stdout);
        return argc < 2 ? 2 : 0;
    }
    if (strcmp(argv[1], "--version") == 0 || strcmp(argv[1], "version") == 0) {
        printf("qc-memory %s (SQLite store)\n", QUIETCLAUDE_VERSION);
        return 0;
    }
    const char *verb = argv[1];
    const char *store_name = "default";
    const char *positional[64];
    int npos = 0;
    int yes = 0;
    int force = 0;
    int remove = 0;
    int limit = 20;
    for (int i = 2; i < argc; i++) {
        if (strcmp(argv[i], "--store") == 0 && i + 1 < argc) {
            store_name = argv[++i];
        } else if (strcmp(argv[i], "--limit") == 0 && i + 1 < argc) {
            limit = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--yes") == 0) {
            yes = 1;
        } else if (strcmp(argv[i], "--force") == 0) {
            force = 1;
        } else if (strcmp(argv[i], "--remove") == 0 && strcmp(verb, "setup") == 0) {
            remove = 1;
        } else if (argv[i][0] != '-' && npos < 64) {
            positional[npos++] = argv[i];
        } else {
            fputs(USAGE, stderr);
            return 2;
        }
    }
    if (strcmp(verb, "setup") == 0) {
        if (npos != 0) {
            fputs(USAGE, stderr);
            return 2;
        }
        return cmd_setup(remove, yes);
    }
    int known = strcmp(verb, "serve") == 0 || strcmp(verb, "search") == 0 || strcmp(verb, "show") == 0
                || strcmp(verb, "forget") == 0 || strcmp(verb, "stats") == 0 || strcmp(verb, "export") == 0
                || strcmp(verb, "import") == 0;
    int wants_one = strcmp(verb, "show") == 0 || strcmp(verb, "forget") == 0 || strcmp(verb, "export") == 0
                    || strcmp(verb, "import") == 0;
    if (!known || (wants_one && npos != 1) || (strcmp(verb, "search") == 0 && npos == 0)
        || ((strcmp(verb, "serve") == 0 || strcmp(verb, "stats") == 0) && npos != 0)) {
        fputs(USAGE, stderr);
        return 2;
    }
    if (!store_name_ok(store_name)) {
        fprintf(stderr, "qc-memory: '%s' is not a store name: use 1 to 32 of a-z, 0-9 and -.\n", store_name);
        return 2;
    }
    char dir[4200];
    if (memory_dir(dir, sizeof dir) != 0) {
        fprintf(stderr, "qc-memory: cannot use %s: %s\n", dir, strerror(errno));
        return 1;
    }
    char path[4300];
    snprintf(path, sizeof path, "%s/%s.db", dir, store_name);
    qc_memory_store *store = NULL;
    int opened = qc_store_open(path, &store);
    if (strcmp(verb, "serve") == 0) {
        log_open(dir);
        log_line(opened == 0 ? "start %s" : "start %s failed", path);
        char open_error[600];
        snprintf(open_error, sizeof open_error, "the memory store cannot be opened: %s", opened == 0 ? "" : qc_store_error());
        if (opened != 0) {
            log_line("%s", open_error);
        }
        int rc = serve(store, open_error);
        qc_store_close(store);
        return rc;
    }
    if (opened != 0) {
        fprintf(stderr, "qc-memory: %s\n", qc_store_error());
        return 1;
    }
    int rc;
    if (strcmp(verb, "search") == 0) {
        char words[2048] = "";
        size_t used = 0;
        for (int i = 0; i < npos && used < sizeof words - 1; i++) {
            int n = snprintf(words + used, sizeof words - used, "%s%s", i > 0 ? " " : "", positional[i]);
            used = n < 0 ? used : used + (size_t)n >= sizeof words ? sizeof words - 1 : used + (size_t)n;
        }
        rc = cmd_search(store, words, limit < 1 ? 20 : limit);
    } else if (strcmp(verb, "show") == 0) {
        rc = cmd_show(store, positional[0]);
    } else if (strcmp(verb, "forget") == 0) {
        rc = cmd_forget(store, positional[0], yes);
    } else if (strcmp(verb, "stats") == 0) {
        rc = cmd_stats(store, path);
    } else if (strcmp(verb, "export") == 0) {
        rc = cmd_tool(store, "mnemosyne_export", "output_path", positional[0], 0);
    } else {
        rc = cmd_tool(store, "mnemosyne_import", "input_path", positional[0], force);
    }
    qc_store_close(store);
    return rc;
}
