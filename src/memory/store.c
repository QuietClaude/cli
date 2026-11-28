#define _POSIX_C_SOURCE 200809L
#ifdef __APPLE__
#define _DARWIN_C_SOURCE
#endif
#include "store.h"
#include "vendor/sqlite3.h"

#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

struct qc_memory_store {
    sqlite3 *db;
};

/* Schema steps, applied in order and never edited once released: a free user may open a file
 * from any older qc-memory, so every step must still run on it. Index = the version it creates. */
static const char *const MIGRATIONS[] = {
    NULL,
    "CREATE TABLE memories ("
    " n INTEGER PRIMARY KEY,"
    " id TEXT NOT NULL UNIQUE,"
    " content TEXT NOT NULL,"
    " source TEXT NOT NULL DEFAULT 'user',"
    " importance REAL NOT NULL DEFAULT 0.5,"
    " metadata TEXT NOT NULL DEFAULT '{}',"
    " scope TEXT NOT NULL DEFAULT 'session',"
    " veracity TEXT NOT NULL DEFAULT 'unknown',"
    " valid_until TEXT,"
    " created_at TEXT NOT NULL,"
    " invalidated_at TEXT,"
    " superseded_by TEXT);"
    "CREATE INDEX memories_created ON memories(created_at);"
    "CREATE VIRTUAL TABLE memories_fts USING fts5(content, content='memories', content_rowid='n',"
    " tokenize='porter unicode61');"
    "CREATE TRIGGER memories_ai AFTER INSERT ON memories BEGIN"
    " INSERT INTO memories_fts(rowid, content) VALUES (new.n, new.content); END;"
    "CREATE TRIGGER memories_ad AFTER DELETE ON memories BEGIN"
    " INSERT INTO memories_fts(memories_fts, rowid, content) VALUES ('delete', old.n, old.content); END;"
    "CREATE TRIGGER memories_au AFTER UPDATE OF content ON memories BEGIN"
    " INSERT INTO memories_fts(memories_fts, rowid, content) VALUES ('delete', old.n, old.content);"
    " INSERT INTO memories_fts(rowid, content) VALUES (new.n, new.content); END;",
#ifdef QC_MEMORY_TESTING
    /* Only in the testing build: proves an older file is carried forward by a newer binary. */
    "ALTER TABLE memories ADD COLUMN qc_test_column TEXT;",
#endif
};

#define SCHEMA_VERSION ((int)(sizeof MIGRATIONS / sizeof MIGRATIONS[0]) - 1)

#define COLUMNS "id, content, source, importance, metadata, scope, veracity, valid_until, created_at, invalidated_at, superseded_by"

static _Thread_local char g_error[512];

static void set_error(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(g_error, sizeof g_error, fmt, ap);
    va_end(ap);
}

static int db_error(qc_memory_store *store, const char *what)
{
    set_error("%s: %s", what, sqlite3_errmsg(store->db));
    return -1;
}

const char *qc_store_error(void)
{
    return g_error;
}

static int exec(qc_memory_store *store, const char *sql)
{
    char *message = NULL;
    if (sqlite3_exec(store->db, sql, NULL, NULL, &message) != SQLITE_OK) {
        set_error("%s", message != NULL ? message : "database error");
        sqlite3_free(message);
        return -1;
    }
    return 0;
}

static int read_version(qc_memory_store *store, int *version)
{
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(store->db, "SELECT version FROM schema_version", -1, &st, NULL) != SQLITE_OK) {
        return db_error(store, "schema");
    }
    *version = sqlite3_step(st) == SQLITE_ROW ? sqlite3_column_int(st, 0) : 0;
    sqlite3_finalize(st);
    return 0;
}

static int migrate(qc_memory_store *store)
{
    if (exec(store, "CREATE TABLE IF NOT EXISTS schema_version (version INTEGER NOT NULL)") != 0) {
        return -1;
    }
    int version = 0;
    if (read_version(store, &version) != 0) {
        return -1;
    }
    if (version > SCHEMA_VERSION) {
        set_error("this memory file was written by a newer qc-memory (schema %d, this one knows %d); update qc-memory",
                  version, SCHEMA_VERSION);
        return -1;
    }
    if (version == SCHEMA_VERSION) {
        return 0;
    }
    if (exec(store, "BEGIN IMMEDIATE") != 0) {
        return -1;
    }
    /* Read again inside the lock: another session may have migrated meanwhile. */
    int failed = read_version(store, &version) != 0;
    for (int v = version + 1; !failed && v <= SCHEMA_VERSION; v++) {
        failed = exec(store, MIGRATIONS[v]) != 0;
    }
    if (!failed) {
        char sql[96];
        snprintf(sql, sizeof sql, "DELETE FROM schema_version; INSERT INTO schema_version VALUES (%d)", SCHEMA_VERSION);
        failed = exec(store, sql) != 0;
    }
    if (failed) {
        char saved[sizeof g_error];
        memcpy(saved, g_error, sizeof saved);
        exec(store, "ROLLBACK");
        memcpy(g_error, saved, sizeof saved);
        return -1;
    }
    return exec(store, "COMMIT");
}

int qc_store_open(const char *path, qc_memory_store **out)
{
    *out = NULL;
    mode_t old = umask(077);
    qc_memory_store *store = calloc(1, sizeof *store);
    if (store == NULL) {
        umask(old);
        set_error("out of memory");
        return -1;
    }
    int rc = sqlite3_open_v2(path, &store->db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_NOFOLLOW, NULL);
    if (rc != SQLITE_OK) {
        set_error("cannot open %s: %s", path, store->db != NULL ? sqlite3_errmsg(store->db) : "out of memory");
        sqlite3_close(store->db);
        free(store);
        umask(old);
        return -1;
    }
    sqlite3_busy_timeout(store->db, 5000);
    int failed = exec(store, "PRAGMA journal_mode=WAL; PRAGMA synchronous=NORMAL; PRAGMA secure_delete=ON") != 0
                 || migrate(store) != 0;
    umask(old);
    if (failed) {
        sqlite3_close(store->db);
        free(store);
        return -1;
    }
    chmod(path, 0600);
    *out = store;
    return 0;
}

void qc_store_close(qc_memory_store *store)
{
    if (store != NULL) {
        sqlite3_close(store->db);
        free(store);
    }
}

int qc_store_schema_version(qc_memory_store *store)
{
    int version = 0;
    return read_version(store, &version) == 0 ? version : -1;
}

/* ---------- rows ---------- */

static char *dup_text(sqlite3_stmt *st, int col)
{
    const unsigned char *text = sqlite3_column_text(st, col);
    return text != NULL ? strdup((const char *)text) : NULL;
}

static void read_row(sqlite3_stmt *st, int first, qc_memory *m)
{
    memset(m, 0, sizeof *m);
    const unsigned char *id = sqlite3_column_text(st, first);
    snprintf(m->id, sizeof m->id, "%s", id != NULL ? (const char *)id : "");
    m->content = dup_text(st, first + 1);
    m->source = dup_text(st, first + 2);
    m->importance = sqlite3_column_double(st, first + 3);
    m->metadata = dup_text(st, first + 4);
    m->scope = dup_text(st, first + 5);
    m->veracity = dup_text(st, first + 6);
    m->valid_until = dup_text(st, first + 7);
    m->created_at = dup_text(st, first + 8);
    m->invalidated_at = dup_text(st, first + 9);
    m->superseded_by = dup_text(st, first + 10);
}

void qc_memory_free(qc_memory *m)
{
    if (m == NULL) {
        return;
    }
    free(m->content);
    free(m->source);
    free(m->metadata);
    free(m->scope);
    free(m->veracity);
    free(m->valid_until);
    free(m->created_at);
    free(m->invalidated_at);
    free(m->superseded_by);
    memset(m, 0, sizeof *m);
}

void qc_memory_list_free(qc_memory_list *list)
{
    for (size_t i = 0; i < list->count; i++) {
        qc_memory_free(&list->items[i]);
    }
    free(list->items);
    list->items = NULL;
    list->count = 0;
}

static int list_push(qc_memory_list *list, sqlite3_stmt *st, int first)
{
    qc_memory *grown = realloc(list->items, sizeof(qc_memory) * (list->count + 1));
    if (grown == NULL) {
        set_error("out of memory");
        return -1;
    }
    list->items = grown;
    read_row(st, first, &list->items[list->count++]);
    return 0;
}

static int new_id(char out[QC_MEMORY_ID_LEN + 1])
{
    unsigned char bytes[QC_MEMORY_ID_LEN / 2];
    int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    ssize_t got = fd >= 0 ? read(fd, bytes, sizeof bytes) : -1;
    if (fd >= 0) {
        close(fd);
    }
    if (got != (ssize_t)sizeof bytes) {
        set_error("cannot read random bytes for an id");
        return -1;
    }
    for (size_t i = 0; i < sizeof bytes; i++) {
        snprintf(out + i * 2, 3, "%02x", bytes[i]);
    }
    return 0;
}

static void bind_text_or_null(sqlite3_stmt *st, int index, const char *value)
{
    if (value != NULL && value[0] != '\0') {
        sqlite3_bind_text(st, index, value, -1, SQLITE_TRANSIENT);
    } else {
        sqlite3_bind_null(st, index);
    }
}

static int insert(qc_memory_store *store, const qc_memory *m, const char *id, int replace)
{
    const char *sql = replace ? "INSERT OR REPLACE INTO memories (" COLUMNS ") VALUES (?1,?2,?3,?4,?5,?6,?7,?8,"
                                "COALESCE(?9, strftime('%Y-%m-%dT%H:%M:%S','now')),?10,?11)"
                              : "INSERT INTO memories (" COLUMNS ") VALUES (?1,?2,?3,?4,?5,?6,?7,?8,"
                                "COALESCE(?9, strftime('%Y-%m-%dT%H:%M:%S','now')),?10,?11)";
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(store->db, sql, -1, &st, NULL) != SQLITE_OK) {
        return db_error(store, "save");
    }
    sqlite3_bind_text(st, 1, id, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(st, 2, m->content, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(st, 3, m->source != NULL && m->source[0] != '\0' ? m->source : "user", -1, SQLITE_TRANSIENT);
    sqlite3_bind_double(st, 4, m->importance);
    sqlite3_bind_text(st, 5, m->metadata != NULL && m->metadata[0] != '\0' ? m->metadata : "{}", -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(st, 6, m->scope != NULL && m->scope[0] != '\0' ? m->scope : "session", -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(st, 7, m->veracity != NULL && m->veracity[0] != '\0' ? m->veracity : "unknown", -1, SQLITE_TRANSIENT);
    bind_text_or_null(st, 8, m->valid_until);
    bind_text_or_null(st, 9, m->created_at);
    bind_text_or_null(st, 10, m->invalidated_at);
    bind_text_or_null(st, 11, m->superseded_by);
    int rc = sqlite3_step(st);
    sqlite3_finalize(st);
    if (rc == SQLITE_CONSTRAINT) {
        return 1;
    }
    return rc == SQLITE_DONE ? 0 : db_error(store, "save");
}

int qc_store_put(qc_memory_store *store, const qc_memory *m, char id_out[QC_MEMORY_ID_LEN + 1])
{
    for (int attempt = 0; attempt < 3; attempt++) {
        if (new_id(id_out) != 0) {
            return -1;
        }
        int rc = insert(store, m, id_out, 0);
        if (rc != 1) {
            return rc;
        }
    }
    set_error("could not find a free id");
    return -1;
}

int qc_store_put_exact(qc_memory_store *store, const qc_memory *m, int replace)
{
    return insert(store, m, m->id, replace);
}

/* ---------- search ---------- */

static int isalnum_ascii(unsigned char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
}

/* Natural-language words to an FTS5 query: each word quoted, joined with OR, so punctuation in the
 * question can never become query syntax. */
static char *fts_query(const char *text)
{
    size_t cap = strlen(text) * 3 + 16;
    char *out = malloc(cap);
    if (out == NULL) {
        return NULL;
    }
    size_t len = 0;
    int words = 0;
    const unsigned char *p = (const unsigned char *)text;
    while (*p != '\0' && words < 32) {
        while (*p != '\0' && !(isalnum_ascii(*p) || *p >= 0x80 || *p == '_')) {
            p++;
        }
        const unsigned char *start = p;
        while (*p != '\0' && (isalnum_ascii(*p) || *p >= 0x80 || *p == '_')) {
            p++;
        }
        if (p > start) {
            len += (size_t)snprintf(out + len, cap - len, "%s\"%.*s\"", words > 0 ? " OR " : "", (int)(p - start),
                                    (const char *)start);
            words++;
        }
    }
    out[len] = '\0';
    if (words == 0) {
        free(out);
        return strdup("");
    }
    return out;
}

static int compare_score(const void *a, const void *b)
{
    double x = ((const qc_memory *)a)->score;
    double y = ((const qc_memory *)b)->score;
    return x < y ? 1 : x > y ? -1 : 0;
}

int qc_store_search(qc_memory_store *store, const char *query, int limit, double fts_weight, double importance_weight,
                    qc_memory_list *out)
{
    out->items = NULL;
    out->count = 0;
    char *match = fts_query(query);
    if (match == NULL) {
        set_error("out of memory");
        return -1;
    }
    if (match[0] == '\0') {
        free(match);
        return 0;
    }
    const char *sql = "SELECT bm25(memories_fts), m.id, m.content, m.source, m.importance, m.metadata, m.scope, m.veracity,"
                      " m.valid_until, m.created_at, m.invalidated_at, m.superseded_by"
                      " FROM memories_fts JOIN memories m ON m.n = memories_fts.rowid"
                      " WHERE memories_fts MATCH ?1 AND m.invalidated_at IS NULL"
                      " AND (m.valid_until IS NULL OR m.valid_until >= date('now'))"
                      " ORDER BY bm25(memories_fts) LIMIT 200";
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(store->db, sql, -1, &st, NULL) != SQLITE_OK) {
        free(match);
        return db_error(store, "search");
    }
    sqlite3_bind_text(st, 1, match, -1, SQLITE_TRANSIENT);
    free(match);
    double best = 0;
    int rc;
    while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
        double strength = -sqlite3_column_double(st, 0);
        if (list_push(out, st, 1) != 0) {
            sqlite3_finalize(st);
            qc_memory_list_free(out);
            return -1;
        }
        out->items[out->count - 1].fts_score = strength;
        if (strength > best) {
            best = strength;
        }
    }
    sqlite3_finalize(st);
    if (rc != SQLITE_DONE) {
        qc_memory_list_free(out);
        return db_error(store, "search");
    }
    for (size_t i = 0; i < out->count; i++) {
        qc_memory *m = &out->items[i];
        m->fts_score = best > 0 ? m->fts_score / best : 0;
        m->score = fts_weight * m->fts_score + importance_weight * m->importance;
    }
    qsort(out->items, out->count, sizeof(qc_memory), compare_score);
    while (limit >= 0 && out->count > (size_t)limit) {
        qc_memory_free(&out->items[--out->count]);
    }
    return 0;
}

/* ---------- single memories ---------- */

int qc_store_get(qc_memory_store *store, const char *id, qc_memory *out)
{
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(store->db, "SELECT " COLUMNS " FROM memories WHERE id = ?1", -1, &st, NULL) != SQLITE_OK) {
        return db_error(store, "read");
    }
    sqlite3_bind_text(st, 1, id, -1, SQLITE_TRANSIENT);
    int rc = sqlite3_step(st);
    if (rc == SQLITE_ROW) {
        read_row(st, 0, out);
    }
    sqlite3_finalize(st);
    return rc == SQLITE_ROW ? 0 : rc == SQLITE_DONE ? 1 : db_error(store, "read");
}

static int run_change(qc_memory_store *store, const char *sql, const char *a, const char *b, const char *what)
{
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(store->db, sql, -1, &st, NULL) != SQLITE_OK) {
        return db_error(store, what);
    }
    sqlite3_bind_text(st, 1, a, -1, SQLITE_TRANSIENT);
    if (b != NULL) {
        sqlite3_bind_text(st, 2, b, -1, SQLITE_TRANSIENT);
    }
    int rc = sqlite3_step(st);
    sqlite3_finalize(st);
    if (rc != SQLITE_DONE) {
        return db_error(store, what);
    }
    return sqlite3_changes(store->db) > 0 ? 0 : 1;
}

int qc_store_update(qc_memory_store *store, const char *id, const char *content, double importance)
{
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(store->db,
                           "UPDATE memories SET content = COALESCE(?2, content), importance = COALESCE(?3, importance)"
                           " WHERE id = ?1",
                           -1, &st, NULL) != SQLITE_OK) {
        return db_error(store, "update");
    }
    sqlite3_bind_text(st, 1, id, -1, SQLITE_TRANSIENT);
    bind_text_or_null(st, 2, content);
    if (importance >= 0) {
        sqlite3_bind_double(st, 3, importance);
    } else {
        sqlite3_bind_null(st, 3);
    }
    int rc = sqlite3_step(st);
    sqlite3_finalize(st);
    if (rc != SQLITE_DONE) {
        return db_error(store, "update");
    }
    return sqlite3_changes(store->db) > 0 ? 0 : 1;
}

int qc_store_invalidate(qc_memory_store *store, const char *id, const char *replacement)
{
    if (replacement != NULL && replacement[0] != '\0') {
        qc_memory other;
        int found = qc_store_get(store, replacement, &other);
        if (found != 0) {
            return found;
        }
        qc_memory_free(&other);
        if (strcmp(replacement, id) == 0) {
            return 1;
        }
        return run_change(store,
                          "UPDATE memories SET invalidated_at = strftime('%Y-%m-%dT%H:%M:%S','now'), superseded_by = ?2"
                          " WHERE id = ?1",
                          id, replacement, "invalidate");
    }
    return run_change(store, "UPDATE memories SET invalidated_at = strftime('%Y-%m-%dT%H:%M:%S','now') WHERE id = ?1", id,
                      NULL, "invalidate");
}

/* Deletes the row, then merges the search index and folds the write-ahead log into the main file,
 * so the forgotten text is not left behind on disk (secure_delete zeroes the freed pages). */
int qc_store_forget(qc_memory_store *store, const char *id)
{
    int rc = run_change(store, "DELETE FROM memories WHERE id = ?1", id, NULL, "forget");
    if (rc == 0) {
        exec(store, "INSERT INTO memories_fts(memories_fts) VALUES ('optimize'); PRAGMA wal_checkpoint(TRUNCATE)");
    }
    return rc;
}

/* ---------- lists ---------- */

typedef struct {
    char *sql;
    size_t len;
    size_t cap;
} sql_buf;

static int sql_add(sql_buf *b, const char *text)
{
    size_t n = strlen(text);
    if (b->len + n + 1 > b->cap) {
        size_t cap = (b->cap + n + 1) * 2;
        char *grown = realloc(b->sql, cap);
        if (grown == NULL) {
            return -1;
        }
        b->sql = grown;
        b->cap = cap;
    }
    memcpy(b->sql + b->len, text, n + 1);
    b->len += n;
    return 0;
}

static int add_in(sql_buf *b, const char *column, size_t count)
{
    if (count == 0) {
        return 0;
    }
    int failed = sql_add(b, " AND ") || sql_add(b, column) || sql_add(b, " IN (");
    for (size_t i = 0; i < count; i++) {
        failed = failed || sql_add(b, i > 0 ? ",?" : "?");
    }
    return failed || sql_add(b, ")");
}

int qc_store_list(qc_memory_store *store, const qc_list_filter *f, qc_memory_list *out)
{
    out->items = NULL;
    out->count = 0;
    sql_buf b = { NULL, 0, 0 };
    int failed = sql_add(&b, "SELECT " COLUMNS " FROM memories WHERE created_at >= ?");
    failed = failed || (f->until != NULL && sql_add(&b, " AND created_at < ?"));
    failed = failed || (f->contains != NULL && sql_add(&b, " AND instr(lower(content), lower(?)) > 0"));
    failed = failed || add_in(&b, "source", f->source_count) || add_in(&b, "veracity", f->veracity_count);
    failed = failed || (f->min_importance > 0 && sql_add(&b, " AND importance >= ?"));
    failed = failed || (!f->include_invalidated && sql_add(&b, " AND invalidated_at IS NULL"));
    if (f->project_count > 0) {
        failed = failed || sql_add(&b, " AND (");
        for (size_t i = 0; i < f->project_count; i++) {
            failed = failed || sql_add(&b, i > 0 ? " OR " : "")
                     || sql_add(&b, "lower(content) LIKE '[' || lower(?) || ']%' OR json_extract(metadata, '$.project') = ?");
        }
        failed = failed || sql_add(&b, ")");
    }
    for (size_t i = 0; i < f->meta_count; i++) {
        failed = failed || sql_add(&b, " AND CAST(json_extract(metadata, '$.\"' || ? || '\"') AS TEXT) = ?");
    }
    failed = failed || sql_add(&b, f->ascending ? " ORDER BY created_at ASC, n ASC" : " ORDER BY created_at DESC, n DESC");
    failed = failed || sql_add(&b, " LIMIT ? OFFSET ?");
    if (failed) {
        free(b.sql);
        set_error("out of memory");
        return -1;
    }
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(store->db, b.sql, -1, &st, NULL) != SQLITE_OK) {
        free(b.sql);
        return db_error(store, "list");
    }
    free(b.sql);
    int i = 1;
    sqlite3_bind_text(st, i++, f->since != NULL ? f->since : "", -1, SQLITE_TRANSIENT);
    if (f->until != NULL) {
        sqlite3_bind_text(st, i++, f->until, -1, SQLITE_TRANSIENT);
    }
    if (f->contains != NULL) {
        sqlite3_bind_text(st, i++, f->contains, -1, SQLITE_TRANSIENT);
    }
    for (size_t k = 0; k < f->source_count; k++) {
        sqlite3_bind_text(st, i++, f->sources[k], -1, SQLITE_TRANSIENT);
    }
    for (size_t k = 0; k < f->veracity_count; k++) {
        sqlite3_bind_text(st, i++, f->veracities[k], -1, SQLITE_TRANSIENT);
    }
    if (f->min_importance > 0) {
        sqlite3_bind_double(st, i++, f->min_importance);
    }
    for (size_t k = 0; k < f->project_count; k++) {
        sqlite3_bind_text(st, i++, f->projects[k], -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st, i++, f->projects[k], -1, SQLITE_TRANSIENT);
    }
    for (size_t k = 0; k < f->meta_count; k++) {
        sqlite3_bind_text(st, i++, f->meta_keys[k], -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st, i++, f->meta_values[k], -1, SQLITE_TRANSIENT);
    }
    sqlite3_bind_int(st, i++, f->limit);
    sqlite3_bind_int(st, i++, f->offset);
    int rc;
    while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
        if (list_push(out, st, 0) != 0) {
            sqlite3_finalize(st);
            qc_memory_list_free(out);
            return -1;
        }
    }
    sqlite3_finalize(st);
    if (rc != SQLITE_DONE) {
        qc_memory_list_free(out);
        return db_error(store, "list");
    }
    return 0;
}

int qc_store_all(qc_memory_store *store, qc_memory_list *out)
{
    out->items = NULL;
    out->count = 0;
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(store->db, "SELECT " COLUMNS " FROM memories ORDER BY created_at ASC, n ASC", -1, &st, NULL)
        != SQLITE_OK) {
        return db_error(store, "export");
    }
    int rc;
    while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
        if (list_push(out, st, 0) != 0) {
            sqlite3_finalize(st);
            qc_memory_list_free(out);
            return -1;
        }
    }
    sqlite3_finalize(st);
    if (rc != SQLITE_DONE) {
        qc_memory_list_free(out);
        return db_error(store, "export");
    }
    return 0;
}

int qc_store_stats_get(qc_memory_store *store, qc_store_stats *out)
{
    memset(out, 0, sizeof *out);
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(store->db,
                           "SELECT count(*), count(*) FILTER (WHERE invalidated_at IS NULL), min(created_at), max(created_at)"
                           " FROM memories",
                           -1, &st, NULL) != SQLITE_OK) {
        return db_error(store, "stats");
    }
    if (sqlite3_step(st) == SQLITE_ROW) {
        out->total = sqlite3_column_int64(st, 0);
        out->valid = sqlite3_column_int64(st, 1);
        out->invalidated = out->total - out->valid;
        const unsigned char *oldest = sqlite3_column_text(st, 2);
        const unsigned char *newest = sqlite3_column_text(st, 3);
        snprintf(out->oldest, sizeof out->oldest, "%s", oldest != NULL ? (const char *)oldest : "");
        snprintf(out->newest, sizeof out->newest, "%s", newest != NULL ? (const char *)newest : "");
    }
    sqlite3_finalize(st);
    return 0;
}
