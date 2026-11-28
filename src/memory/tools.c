#define _POSIX_C_SOURCE 200809L
#ifdef __APPLE__
#define _DARWIN_C_SOURCE
#endif
#include "tools.h"
#include "secret.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define CONTENT_MAX 20000
#define METADATA_MAX 4096
#define RECALL_CONTENT 500 /* Mnemosyne shows about 500 characters per recall result */
#define PREVIEW 100
#define IMPORT_MAX (50L * 1024 * 1024)

typedef cJSON *(*tool_fn)(qc_memory_store *store, const cJSON *args, int *is_error);

typedef struct {
    const char *name;
    const char *description;
    const char *schema; /* JSON Schema for the arguments */
    tool_fn run;
} tool_row;

/* ---------- small helpers ---------- */

void qc_cut_utf8(const char *text, size_t max_bytes, char *out, size_t cap)
{
    size_t len = strlen(text);
    if (len > max_bytes) {
        len = max_bytes;
        while (len > 0 && ((unsigned char)text[len] & 0xC0) == 0x80) {
            len--;
        }
    }
    if (len >= cap) {
        len = cap - 1;
    }
    memcpy(out, text, len);
    out[len] = '\0';
}

static const char *arg_str(const cJSON *args, const char *key)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(args, key);
    return cJSON_IsString(v) ? v->valuestring : NULL;
}

static int arg_num(const cJSON *args, const char *key, double *out)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(args, key);
    if (cJSON_IsNumber(v) && isfinite(v->valuedouble)) {
        *out = v->valuedouble;
        return 1;
    }
    return 0;
}

static int arg_bool(const cJSON *args, const char *key)
{
    return cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(args, key));
}

static cJSON *fail(int *is_error, const char *status, const char *message)
{
    *is_error = 1;
    cJSON *r = cJSON_CreateObject();
    cJSON_AddStringToObject(r, "status", status);
    cJSON_AddStringToObject(r, "error", message);
    return r;
}

static cJSON *not_found(const char *id)
{
    cJSON *r = cJSON_CreateObject();
    cJSON_AddStringToObject(r, "status", "memory_not_found");
    cJSON_AddStringToObject(r, "memory_id", id);
    return r;
}

static cJSON *store_failed(int *is_error)
{
    return fail(is_error, "error", qc_store_error());
}

static void add_nullable(cJSON *o, const char *key, const char *value)
{
    if (value != NULL) {
        cJSON_AddStringToObject(o, key, value);
    } else {
        cJSON_AddNullToObject(o, key);
    }
}

static double round4(double x)
{
    return round(x * 10000.0) / 10000.0;
}

static int valid_date(const char *s)
{
    if (strlen(s) != 10 || s[4] != '-' || s[7] != '-') {
        return 0;
    }
    for (int i = 0; i < 10; i++) {
        if (i != 4 && i != 7 && !isdigit((unsigned char)s[i])) {
            return 0;
        }
    }
    return 1;
}

/* YYYY-MM-DD or YYYY-MM-DDTHH:MM[:SS] (a trailing Z or offset is dropped: times are UTC). */
static int valid_time(const char *s, char *out, size_t cap)
{
    if (strlen(s) < 10) {
        return 0;
    }
    char date[11];
    memcpy(date, s, 10);
    date[10] = '\0';
    if (!valid_date(date)) {
        return 0;
    }
    size_t keep = 10;
    if (s[10] == 'T' || s[10] == ' ') {
        keep = 11;
        while (keep < 19 && (isdigit((unsigned char)s[keep]) || s[keep] == ':')) {
            keep++;
        }
    }
    snprintf(out, cap, "%.*s", (int)keep, s);
    if (keep > 10) {
        out[10] = 'T';
    }
    return 1;
}

static const char *const VERACITIES[] = { "stated", "inferred", "tool", "imported", "unknown" };

static const char *known_veracity(const char *v)
{
    for (size_t i = 0; v != NULL && i < sizeof VERACITIES / sizeof VERACITIES[0]; i++) {
        if (strcmp(v, VERACITIES[i]) == 0) {
            return VERACITIES[i];
        }
    }
    return "unknown";
}

static double clamp01(double x)
{
    return x < 0 ? 0 : x > 1 ? 1 : x;
}

static cJSON *memory_json(const qc_memory *m, int full_content, int metadata_object)
{
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "id", m->id);
    if (full_content) {
        cJSON_AddStringToObject(o, "content", m->content);
    } else {
        char cut[RECALL_CONTENT + 1];
        qc_cut_utf8(m->content, RECALL_CONTENT, cut, sizeof cut);
        cJSON_AddStringToObject(o, "content", cut);
    }
    cJSON_AddStringToObject(o, "source", m->source);
    cJSON_AddStringToObject(o, "timestamp", m->created_at);
    cJSON_AddNumberToObject(o, "importance", round4(m->importance));
    if (metadata_object) {
        cJSON *meta = cJSON_Parse(m->metadata != NULL ? m->metadata : "{}");
        cJSON_AddItemToObject(o, "metadata", cJSON_IsObject(meta) ? meta : cJSON_CreateObject());
        if (!cJSON_IsObject(meta)) {
            cJSON_Delete(meta);
        }
    } else {
        cJSON_AddStringToObject(o, "metadata", m->metadata != NULL ? m->metadata : "{}");
    }
    cJSON_AddStringToObject(o, "scope", m->scope);
    cJSON_AddStringToObject(o, "veracity", m->veracity);
    add_nullable(o, "valid_until", m->valid_until);
    add_nullable(o, "invalidated_at", m->invalidated_at);
    add_nullable(o, "superseded_by", m->superseded_by);
    return o;
}

/* Fills a memory from tool or import arguments. Returns NULL when fine, else the problem. */
static const char *memory_from(const cJSON *args, qc_memory *m, char *meta_buf, size_t meta_cap, char *date_buf)
{
    memset(m, 0, sizeof *m);
    const char *content = arg_str(args, "content");
    if (content == NULL || content[strspn(content, " \t\r\n")] == '\0') {
        return "content is required";
    }
    if (strlen(content) > CONTENT_MAX) {
        return "content is longer than 20000 bytes; save a short summary instead";
    }
    const char *secret = qc_secret_reason(content);
    if (secret != NULL) {
        static char why[160];
        snprintf(why, sizeof why, "refused: the content looks like it holds %s. Memories must never hold keys, tokens or "
                 "passwords; save where the secret lives instead.", secret);
        return why;
    }
    m->content = (char *)content;
    double importance = 0.5;
    arg_num(args, "importance", &importance);
    m->importance = clamp01(importance);
    const char *source = arg_str(args, "source");
    m->source = (char *)(source != NULL && source[0] != '\0' && strlen(source) <= 32 ? source : "user");
    const char *scope = arg_str(args, "scope");
    m->scope = (char *)(scope != NULL && strcmp(scope, "global") == 0 ? "global" : "session");
    m->veracity = (char *)known_veracity(arg_str(args, "veracity"));
    const char *until = arg_str(args, "valid_until");
    if (until != NULL && until[0] != '\0') {
        if (!valid_date(until)) {
            return "valid_until must be a date like 2026-12-31";
        }
        snprintf(date_buf, 11, "%s", until);
        m->valid_until = date_buf;
    }
    const cJSON *meta = cJSON_GetObjectItemCaseSensitive(args, "metadata");
    snprintf(meta_buf, meta_cap, "{}");
    if (cJSON_IsObject(meta)) {
        char *text = cJSON_PrintUnformatted(meta);
        if (text == NULL || strlen(text) >= meta_cap || strlen(text) > METADATA_MAX) {
            cJSON_free(text);
            return "metadata is larger than 4096 bytes";
        }
        if (qc_secret_reason(text) != NULL) {
            cJSON_free(text);
            return "refused: the metadata looks like it holds a key, token or password";
        }
        snprintf(meta_buf, meta_cap, "%s", text);
        cJSON_free(text);
    }
    m->metadata = meta_buf;
    return NULL;
}

/* ---------- tools ---------- */

static cJSON *tool_remember(qc_memory_store *store, const cJSON *args, int *is_error)
{
    qc_memory m;
    char meta[METADATA_MAX + 1];
    char date[11];
    const char *problem = memory_from(args, &m, meta, sizeof meta, date);
    if (problem != NULL) {
        return fail(is_error, strncmp(problem, "refused", 7) == 0 ? "refused" : "error", problem);
    }
    char id[QC_MEMORY_ID_LEN + 1];
    if (qc_store_put(store, &m, id) != 0) {
        return store_failed(is_error);
    }
    char preview[PREVIEW + 1];
    qc_cut_utf8(m.content, PREVIEW, preview, sizeof preview);
    cJSON *r = cJSON_CreateObject();
    cJSON_AddStringToObject(r, "status", "stored");
    cJSON_AddStringToObject(r, "memory_id", id);
    cJSON_AddStringToObject(r, "content_preview", preview);
    cJSON_AddStringToObject(r, "bank", "default");
    return r;
}

static cJSON *tool_recall(qc_memory_store *store, const cJSON *args, int *is_error)
{
    const char *query = arg_str(args, "query");
    if (query == NULL) {
        return fail(is_error, "error", "query is required");
    }
    double limit = 5;
    arg_num(args, "limit", &limit);
    limit = limit < 1 ? 1 : limit > 50 ? 50 : limit;
    double fts = 0.3;
    double imp = 0.2;
    arg_num(args, "fts_weight", &fts);
    arg_num(args, "importance_weight", &imp);
    qc_memory_list found;
    if (qc_store_search(store, query, (int)limit, fts, imp, &found) != 0) {
        return store_failed(is_error);
    }
    cJSON *r = cJSON_CreateObject();
    cJSON_AddStringToObject(r, "status", "ok");
    cJSON_AddNumberToObject(r, "count", (double)found.count);
    cJSON *results = cJSON_AddArrayToObject(r, "results");
    for (size_t i = 0; i < found.count; i++) {
        cJSON *o = memory_json(&found.items[i], 0, 0);
        cJSON_DeleteItemFromObjectCaseSensitive(o, "metadata");
        cJSON_DeleteItemFromObjectCaseSensitive(o, "invalidated_at");
        cJSON_AddNumberToObject(o, "score", round4(found.items[i].score));
        cJSON_AddNumberToObject(o, "fts_score", round4(found.items[i].fts_score));
        cJSON_AddItemToArray(results, o);
    }
    cJSON_AddStringToObject(r, "bank", "default");
    qc_memory_list_free(&found);
    return r;
}

static cJSON *tool_get(qc_memory_store *store, const cJSON *args, int *is_error)
{
    const char *id = arg_str(args, "memory_id");
    if (id == NULL) {
        return fail(is_error, "error", "memory_id is required");
    }
    qc_memory m;
    int rc = qc_store_get(store, id, &m);
    if (rc < 0) {
        return store_failed(is_error);
    }
    if (rc > 0) {
        return not_found(id);
    }
    cJSON *r = cJSON_CreateObject();
    cJSON_AddStringToObject(r, "status", "ok");
    cJSON *o = memory_json(&m, 1, 0);
    cJSON_AddStringToObject(o, "created_at", m.created_at);
    cJSON_AddItemToObject(r, "memory", o);
    qc_memory_free(&m);
    return r;
}

static cJSON *tool_update(qc_memory_store *store, const cJSON *args, int *is_error)
{
    const char *id = arg_str(args, "memory_id");
    if (id == NULL) {
        return fail(is_error, "error", "memory_id is required");
    }
    const char *content = arg_str(args, "content");
    double importance = -1;
    if (arg_num(args, "importance", &importance)) {
        importance = clamp01(importance);
    }
    if (content != NULL) {
        if (strlen(content) > CONTENT_MAX) {
            return fail(is_error, "error", "content is longer than 20000 bytes");
        }
        const char *secret = qc_secret_reason(content);
        if (secret != NULL) {
            return fail(is_error, "refused", "refused: the new content looks like it holds a key, token or password");
        }
    }
    int rc = qc_store_update(store, id, content, importance);
    if (rc < 0) {
        return store_failed(is_error);
    }
    if (rc > 0) {
        return not_found(id);
    }
    cJSON *r = cJSON_CreateObject();
    cJSON_AddStringToObject(r, "status", "updated");
    cJSON_AddStringToObject(r, "memory_id", id);
    return r;
}

static cJSON *tool_invalidate(qc_memory_store *store, const cJSON *args, int *is_error)
{
    const char *id = arg_str(args, "memory_id");
    if (id == NULL) {
        return fail(is_error, "error", "memory_id is required");
    }
    const char *replacement = arg_str(args, "replacement_id");
    int rc = qc_store_invalidate(store, id, replacement);
    if (rc < 0) {
        return store_failed(is_error);
    }
    if (rc > 0) {
        return not_found(id);
    }
    cJSON *r = cJSON_CreateObject();
    cJSON_AddStringToObject(r, "status", "invalidated");
    cJSON_AddStringToObject(r, "memory_id", id);
    if (replacement != NULL && replacement[0] != '\0') {
        cJSON_AddStringToObject(r, "replacement_id", replacement);
    }
    return r;
}

static cJSON *tool_forget(qc_memory_store *store, const cJSON *args, int *is_error)
{
    const char *id = arg_str(args, "memory_id");
    if (id == NULL) {
        return fail(is_error, "error", "memory_id is required");
    }
    int rc = qc_store_forget(store, id);
    if (rc < 0) {
        return store_failed(is_error);
    }
    if (rc > 0) {
        return not_found(id);
    }
    cJSON *r = cJSON_CreateObject();
    cJSON_AddStringToObject(r, "status", "forgotten");
    cJSON_AddStringToObject(r, "memory_id", id);
    return r;
}

/* "7d" or an ISO date or time; out is the UTC start in the store's format. */
static int parse_since(const char *since, char *out, size_t cap)
{
    size_t len = strlen(since);
    if (len >= 2 && since[len - 1] == 'd') {
        char *end = NULL;
        long days = strtol(since, &end, 10);
        if (end == since + len - 1 && days >= 0 && days <= 36500) {
            time_t t = time(NULL) - (time_t)days * 86400;
            struct tm tm;
            gmtime_r(&t, &tm);
            strftime(out, cap, "%Y-%m-%dT%H:%M:%S", &tm);
            return 1;
        }
        return 0;
    }
    return valid_time(since, out, cap);
}

static size_t string_array(const cJSON *args, const char *key, const char **out, size_t cap)
{
    size_t n = 0;
    const cJSON *item;
    cJSON_ArrayForEach(item, cJSON_GetObjectItemCaseSensitive(args, key)) {
        if (cJSON_IsString(item) && n < cap) {
            out[n++] = item->valuestring;
        }
    }
    return n;
}

static void count_into(cJSON *object, const char *key)
{
    cJSON *n = cJSON_GetObjectItemCaseSensitive(object, key);
    if (n != NULL) {
        cJSON_SetNumberValue(n, n->valuedouble + 1);
    } else {
        cJSON_AddNumberToObject(object, key, 1);
    }
}

static cJSON *tool_list(qc_memory_store *store, const cJSON *args, int *is_error)
{
    const char *since_arg = arg_str(args, "since");
    char since[32];
    char until[32];
    if (since_arg == NULL || !parse_since(since_arg, since, sizeof since)) {
        return fail(is_error, "error", "since is required: a date like 2026-11-01 or a number of days like 7d");
    }
    const char *until_arg = arg_str(args, "until");
    if (until_arg != NULL && !valid_time(until_arg, until, sizeof until)) {
        return fail(is_error, "error", "until must be a date like 2026-11-30");
    }
    const char *sources[16];
    const char *veracities[8];
    const char *projects[16];
    const char *meta_keys[16];
    const char *meta_values[16];
    char meta_numbers[16][32];
    size_t meta_count = 0;
    const cJSON *meta;
    cJSON_ArrayForEach(meta, cJSON_GetObjectItemCaseSensitive(args, "metadata")) {
        if (meta_count >= 16 || meta->string == NULL || strspn(meta->string, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-")
                                                         != strlen(meta->string)) {
            continue;
        }
        meta_keys[meta_count] = meta->string;
        if (cJSON_IsString(meta)) {
            meta_values[meta_count++] = meta->valuestring;
        } else if (cJSON_IsNumber(meta)) {
            snprintf(meta_numbers[meta_count], sizeof meta_numbers[0], "%g", meta->valuedouble);
            meta_values[meta_count] = meta_numbers[meta_count];
            meta_count++;
        } else if (cJSON_IsBool(meta)) {
            meta_values[meta_count++] = cJSON_IsTrue(meta) ? "1" : "0";
        }
    }
    double limit = 100;
    double offset = 0;
    double min_importance = 0;
    arg_num(args, "limit", &limit);
    arg_num(args, "offset", &offset);
    arg_num(args, "min_importance", &min_importance);
    const char *order = arg_str(args, "order");
    int summary = arg_bool(args, "summary");
    qc_list_filter f = {
        .since = since,
        .until = until_arg != NULL ? until : NULL,
        .contains = arg_str(args, "contains"),
        .sources = sources,
        .source_count = string_array(args, "sources", sources, 16),
        .veracities = veracities,
        .veracity_count = string_array(args, "veracity", veracities, 8),
        .projects = projects,
        .project_count = string_array(args, "projects", projects, 16),
        .meta_keys = meta_keys,
        .meta_values = meta_values,
        .meta_count = meta_count,
        .min_importance = clamp01(min_importance),
        .include_invalidated = arg_bool(args, "include_invalidated"),
        .limit = summary ? 100000 : (int)(limit < 1 ? 1 : limit > 200 ? 200 : limit),
        .offset = summary ? 0 : (int)(offset < 0 ? 0 : offset),
        .ascending = order != NULL && strcmp(order, "asc") == 0,
    };
    qc_memory_list found;
    if (qc_store_list(store, &f, &found) != 0) {
        return store_failed(is_error);
    }
    cJSON *r = cJSON_CreateObject();
    cJSON_AddStringToObject(r, "status", "ok");
    if (summary) {
        cJSON_AddNumberToObject(r, "total", (double)found.count);
        cJSON *by_project = cJSON_AddObjectToObject(r, "by_project");
        cJSON *by_source = cJSON_AddObjectToObject(r, "by_source");
        cJSON *by_day = cJSON_AddObjectToObject(r, "by_day");
        for (size_t i = 0; i < found.count; i++) {
            const qc_memory *m = &found.items[i];
            char project[64] = "";
            if (m->content[0] == '[') {
                size_t n = strcspn(m->content + 1, "]");
                if (m->content[1 + n] == ']' && n > 0 && n < sizeof project) {
                    snprintf(project, sizeof project, "%.*s", (int)n, m->content + 1);
                }
            }
            count_into(by_project, project[0] != '\0' ? project : "(none)");
            count_into(by_source, m->source);
            char day[11];
            snprintf(day, sizeof day, "%.10s", m->created_at);
            count_into(by_day, day);
        }
    } else {
        cJSON_AddNumberToObject(r, "count", (double)found.count);
        cJSON *items = cJSON_AddArrayToObject(r, "memories");
        for (size_t i = 0; i < found.count; i++) {
            cJSON_AddItemToArray(items, memory_json(&found.items[i], 1, 1));
        }
    }
    qc_memory_list_free(&found);
    return r;
}

static char *now_text(void)
{
    static char buf[32];
    time_t t = time(NULL);
    struct tm tm;
    gmtime_r(&t, &tm);
    strftime(buf, sizeof buf, "%Y-%m-%dT%H:%M:%SZ", &tm);
    return buf;
}

static cJSON *tool_export(qc_memory_store *store, const cJSON *args, int *is_error)
{
    const char *path = arg_str(args, "output_path");
    if (path == NULL || path[0] != '/') {
        return fail(is_error, "error", "output_path must be an absolute path to a new file");
    }
    qc_memory_list all;
    if (qc_store_all(store, &all) != 0) {
        return store_failed(is_error);
    }
    cJSON *doc = cJSON_CreateObject();
    cJSON_AddStringToObject(doc, "format", "qc-memory");
    cJSON_AddNumberToObject(doc, "version", 1);
    cJSON_AddStringToObject(doc, "exported_at", now_text());
    cJSON *items = cJSON_AddArrayToObject(doc, "memories");
    for (size_t i = 0; i < all.count; i++) {
        cJSON_AddItemToArray(items, memory_json(&all.items[i], 1, 1));
    }
    size_t count = all.count;
    qc_memory_list_free(&all);
    char *text = cJSON_Print(doc);
    cJSON_Delete(doc);
    int fd = text != NULL ? open(path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600) : -1;
    if (fd < 0) {
        int err = errno;
        cJSON_free(text);
        char message[512];
        snprintf(message, sizeof message, "cannot create %s: %s (export never overwrites a file)", path, strerror(err));
        return fail(is_error, "error", message);
    }
    size_t len = strlen(text);
    size_t done = 0;
    while (done < len) {
        ssize_t w = write(fd, text + done, len - done);
        if (w < 0 && errno == EINTR) {
            continue;
        }
        if (w <= 0) {
            break;
        }
        done += (size_t)w;
    }
    int ok = done == len && close(fd) == 0;
    cJSON_free(text);
    if (!ok) {
        unlink(path);
        return fail(is_error, "error", "writing the export failed");
    }
    cJSON *r = cJSON_CreateObject();
    cJSON_AddStringToObject(r, "status", "ok");
    cJSON_AddStringToObject(r, "path", path);
    cJSON_AddNumberToObject(r, "count", (double)count);
    return r;
}

static char *read_file(const char *path, long max)
{
    int fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) {
        return NULL;
    }
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size > max) {
        close(fd);
        return NULL;
    }
    char *buf = malloc((size_t)st.st_size + 1);
    size_t done = 0;
    while (buf != NULL && done < (size_t)st.st_size) {
        ssize_t n = read(fd, buf + done, (size_t)st.st_size - done);
        if (n <= 0) {
            break;
        }
        done += (size_t)n;
    }
    close(fd);
    if (buf != NULL) {
        buf[done] = '\0';
    }
    return buf;
}

static int import_id_ok(const char *id)
{
    size_t len = strlen(id);
    return len >= 1 && len <= 64 && strspn(id, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-") == len;
}

static cJSON *tool_import(qc_memory_store *store, const cJSON *args, int *is_error)
{
    if (arg_str(args, "provider") != NULL) {
        return fail(is_error, "error", "qc-memory imports files only (an export from qc-memory or Mnemosyne)");
    }
    const char *path = arg_str(args, "input_path");
    if (path == NULL) {
        return fail(is_error, "error", "input_path is required");
    }
    char *text = read_file(path, IMPORT_MAX);
    cJSON *doc = text != NULL ? cJSON_Parse(text) : NULL;
    free(text);
    const cJSON *items = cJSON_IsArray(doc) ? doc : cJSON_GetObjectItemCaseSensitive(doc, "memories");
    if (!cJSON_IsArray(items)) {
        cJSON_Delete(doc);
        return fail(is_error, "error", "the file is missing, larger than 50 MB, or not an export (a JSON list of memories)");
    }
    int dry_run = arg_bool(args, "dry_run");
    int force = arg_bool(args, "force");
    long imported = 0;
    long skipped = 0;
    long refused = 0;
    long bad = 0;
    const cJSON *item;
    cJSON_ArrayForEach(item, items) {
        qc_memory m;
        char meta[METADATA_MAX + 1];
        char date[11];
        cJSON *copy = cJSON_Duplicate(item, 1);
        /* Mnemosyne's get returns metadata as a JSON string; accept both. */
        const cJSON *meta_item = cJSON_GetObjectItemCaseSensitive(copy, "metadata");
        if (cJSON_IsString(meta_item)) {
            cJSON *parsed = cJSON_Parse(meta_item->valuestring);
            cJSON_ReplaceItemInObjectCaseSensitive(copy, "metadata", cJSON_IsObject(parsed) ? parsed : cJSON_CreateObject());
            if (!cJSON_IsObject(parsed)) {
                cJSON_Delete(parsed);
            }
        }
        const char *problem = cJSON_IsObject(copy) ? memory_from(copy, &m, meta, sizeof meta, date) : "not an object";
        if (problem != NULL) {
            if (strncmp(problem, "refused", 7) == 0) {
                refused++;
            } else {
                bad++;
            }
            cJSON_Delete(copy);
            continue;
        }
        const char *id = arg_str(copy, "id");
        char created[32] = "";
        const char *when = arg_str(copy, "timestamp") != NULL ? arg_str(copy, "timestamp") : arg_str(copy, "created_at");
        if (when != NULL && valid_time(when, created, sizeof created)) {
            m.created_at = created;
        }
        const char *invalidated = arg_str(copy, "invalidated_at");
        char invalid_at[32];
        if (invalidated != NULL && valid_time(invalidated, invalid_at, sizeof invalid_at)) {
            m.invalidated_at = invalid_at;
        }
        const char *superseded = arg_str(copy, "superseded_by");
        m.superseded_by = superseded != NULL && import_id_ok(superseded) ? (char *)superseded : NULL;
        int rc = 0;
        if (dry_run) {
            qc_memory existing;
            if (id != NULL && import_id_ok(id) && qc_store_get(store, id, &existing) == 0) {
                qc_memory_free(&existing);
                rc = force ? 0 : 1;
            }
        } else if (id != NULL && import_id_ok(id)) {
            snprintf(m.id, sizeof m.id, "%.16s", id);
            if (strlen(id) > QC_MEMORY_ID_LEN) {
                char fresh[QC_MEMORY_ID_LEN + 1];
                rc = qc_store_put(store, &m, fresh);
            } else {
                rc = qc_store_put_exact(store, &m, force);
            }
        } else {
            char fresh[QC_MEMORY_ID_LEN + 1];
            rc = qc_store_put(store, &m, fresh);
        }
        cJSON_Delete(copy);
        if (rc < 0) {
            cJSON_Delete(doc);
            return store_failed(is_error);
        }
        if (rc == 1) {
            skipped++;
        } else {
            imported++;
        }
    }
    cJSON_Delete(doc);
    cJSON *r = cJSON_CreateObject();
    cJSON_AddStringToObject(r, "status", "ok");
    cJSON_AddBoolToObject(r, "dry_run", dry_run);
    cJSON_AddNumberToObject(r, "imported", (double)imported);
    cJSON_AddNumberToObject(r, "skipped_existing", (double)skipped);
    cJSON_AddNumberToObject(r, "refused_secrets", (double)refused);
    cJSON_AddNumberToObject(r, "invalid", (double)bad);
    return r;
}

/* ---------- the table ---------- */

#define BANK_ARG "\"bank\":{\"type\":\"string\",\"description\":\"Accepted for compatibility with Mnemosyne and ignored: qc-memory has one store per server.\"}"
#define ID_ARG(what) "\"memory_id\":{\"type\":\"string\",\"description\":\"" what "\"}"

static const tool_row TOOLS[] = {
    { "mnemosyne_remember",
      "Store a durable memory on this computer (qc-memory, a local SQLite store). Use for facts, decisions, preferences "
      "and fixes that should persist across sessions. Never store keys, tokens or passwords: content that looks like one "
      "is refused. importance 0.0-1.0 surfaces a memory more often. veracity: stated, tool, inferred, imported or unknown. "
      "extract and extract_entities are accepted and ignored.",
      "{\"type\":\"object\",\"properties\":{\"content\":{\"type\":\"string\",\"description\":\"The memory content to store.\"},"
      "\"importance\":{\"type\":\"number\",\"default\":0.5},\"source\":{\"type\":\"string\",\"default\":\"user\","
      "\"description\":\"preference, fact, decision, insight, task, ...\"},\"metadata\":{\"type\":\"object\",\"default\":{}},"
      "\"scope\":{\"type\":\"string\",\"default\":\"session\",\"description\":\"'session' or 'global'.\"},"
      "\"valid_until\":{\"type\":\"string\",\"default\":\"\",\"description\":\"Optional expiry date YYYY-MM-DD.\"},"
      "\"veracity\":{\"type\":\"string\",\"default\":\"unknown\"},\"extract\":{\"type\":\"boolean\",\"default\":false},"
      "\"extract_entities\":{\"type\":\"boolean\",\"default\":false}," BANK_ARG "},\"required\":[\"content\"]}",
      tool_remember },
    { "mnemosyne_recall",
      "Search the memories on this computer. Search is by keywords (SQLite full-text search with word stems), ranked with "
      "importance; there is no meaning-based (vector) search, so use the words the memory would contain, such as the "
      "project name and the feature. vec_weight and the temporal arguments are accepted and ignored.",
      "{\"type\":\"object\",\"properties\":{\"query\":{\"type\":\"string\",\"description\":\"Words to search for.\"},"
      "\"limit\":{\"type\":\"integer\",\"default\":5},\"fts_weight\":{\"type\":[\"number\",\"null\"],\"description\":\"Default 0.3.\"},"
      "\"importance_weight\":{\"type\":[\"number\",\"null\"],\"description\":\"Default 0.2.\"},"
      "\"vec_weight\":{\"type\":[\"number\",\"null\"]},\"temporal_weight\":{\"type\":\"number\"},"
      "\"temporal_halflife\":{\"type\":\"number\"},\"query_time\":{\"type\":\"string\"},\"explain\":{\"type\":\"boolean\"},"
      BANK_ARG "},\"required\":[\"query\"]}",
      tool_recall },
    { "mnemosyne_get", "Retrieve one memory by its id, with every field. Pure read.",
      "{\"type\":\"object\",\"properties\":{" ID_ARG("The memory ID to retrieve.") "," BANK_ARG "},\"required\":[\"memory_id\"]}",
      tool_get },
    { "mnemosyne_update", "Update the content or importance of an existing memory by id.",
      "{\"type\":\"object\",\"properties\":{" ID_ARG("ID of the memory to update") ",\"content\":{\"type\":\"string\"},"
      "\"importance\":{\"type\":\"number\"}," BANK_ARG "},\"required\":[\"memory_id\"]}",
      tool_update },
    { "mnemosyne_invalidate",
      "Mark a memory as outdated so recall skips it; optionally name the memory that replaces it (replacement_id).",
      "{\"type\":\"object\",\"properties\":{" ID_ARG("ID of memory to invalidate.") ",\"replacement_id\":{\"type\":\"string\","
      "\"default\":\"\"}," BANK_ARG "},\"required\":[\"memory_id\"]}",
      tool_invalidate },
    { "mnemosyne_forget", "Permanently delete a memory by id.",
      "{\"type\":\"object\",\"properties\":{" ID_ARG("ID of the memory to delete") "," BANK_ARG "},\"required\":[\"memory_id\"]}",
      tool_forget },
    { "mnemosyne_list",
      "List memories saved in a time window with full content. Read-only; use mnemosyne_recall for search. Filters combine "
      "with AND. projects match the leading [prefix] of content or metadata.project. summary=true returns counts only.",
      "{\"type\":\"object\",\"properties\":{\"since\":{\"type\":\"string\",\"description\":\"ISO date or time in UTC, or 'Nd' "
      "for the last N days.\"},\"until\":{\"type\":\"string\"},\"contains\":{\"type\":\"string\"},"
      "\"sources\":{\"type\":\"array\",\"items\":{\"type\":\"string\"}},\"veracity\":{\"type\":\"array\",\"items\":{\"type\":\"string\"}},"
      "\"projects\":{\"type\":\"array\",\"items\":{\"type\":\"string\"}},\"metadata\":{\"type\":\"object\"},"
      "\"min_importance\":{\"type\":\"number\"},\"include_invalidated\":{\"type\":\"boolean\",\"default\":false},"
      "\"limit\":{\"type\":\"integer\",\"default\":100,\"minimum\":1,\"maximum\":200},\"offset\":{\"type\":\"integer\",\"default\":0},"
      "\"order\":{\"type\":\"string\",\"enum\":[\"desc\",\"asc\"],\"default\":\"desc\"},\"summary\":{\"type\":\"boolean\",\"default\":false}},"
      "\"required\":[\"since\"]}",
      tool_list },
    { "mnemosyne_export", "Export every memory to a new JSON file (never overwrites one), for backup or moving to another computer.",
      "{\"type\":\"object\",\"properties\":{\"output_path\":{\"type\":\"string\",\"description\":\"Absolute path of the new file.\"},"
      BANK_ARG "},\"required\":[\"output_path\"]}",
      tool_export },
    { "mnemosyne_import",
      "Import memories from an export file of qc-memory or Mnemosyne. Idempotent: memories whose id already exists are "
      "skipped unless force is true. Entries that look like secrets are refused.",
      "{\"type\":\"object\",\"properties\":{\"input_path\":{\"type\":\"string\"},\"dry_run\":{\"type\":\"boolean\",\"default\":false},"
      "\"force\":{\"type\":\"boolean\",\"default\":false}," BANK_ARG "},\"required\":[\"input_path\"]}",
      tool_import },
};

cJSON *qc_tools_list(void)
{
    cJSON *tools = cJSON_CreateArray();
    for (size_t i = 0; i < sizeof TOOLS / sizeof TOOLS[0]; i++) {
        cJSON *t = cJSON_CreateObject();
        cJSON_AddStringToObject(t, "name", TOOLS[i].name);
        cJSON_AddStringToObject(t, "description", TOOLS[i].description);
        cJSON_AddItemToObject(t, "inputSchema", cJSON_Parse(TOOLS[i].schema));
        cJSON_AddItemToArray(tools, t);
    }
    return tools;
}

cJSON *qc_tool_call(qc_memory_store *store, const char *name, const cJSON *args, int *is_error)
{
    *is_error = 0;
    for (size_t i = 0; i < sizeof TOOLS / sizeof TOOLS[0]; i++) {
        if (strcmp(TOOLS[i].name, name) == 0) {
            cJSON *empty = NULL;
            if (!cJSON_IsObject(args)) {
                empty = cJSON_CreateObject();
                args = empty;
            }
            cJSON *r = TOOLS[i].run(store, args, is_error);
            cJSON_Delete(empty);
            return r;
        }
    }
    return NULL;
}
