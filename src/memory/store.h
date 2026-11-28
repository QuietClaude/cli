#ifndef QC_MEMORY_STORE_H
#define QC_MEMORY_STORE_H

/* The memory store behind qc-memory: one SQLite file per store, full-text index on content.
 * Every other file talks to it through this interface, so another store kind is one more .c file. */

#include <stddef.h>

#define QC_MEMORY_ID_LEN 16

typedef struct {
    char id[QC_MEMORY_ID_LEN + 1];
    char *content;
    char *source;
    double importance;
    char *metadata; /* JSON object text */
    char *scope;
    char *veracity;
    char *valid_until;    /* YYYY-MM-DD or NULL */
    char *created_at;     /* YYYY-MM-DDTHH:MM:SS, UTC */
    char *invalidated_at; /* NULL while valid */
    char *superseded_by;  /* NULL or an id */
    double score;         /* recall only */
    double fts_score;     /* recall only, 0 to 1 */
} qc_memory;

typedef struct {
    qc_memory *items;
    size_t count;
} qc_memory_list;

typedef struct qc_memory_store qc_memory_store;

typedef struct {
    const char *since; /* inclusive, YYYY-MM-DD[THH:MM:SS] */
    const char *until; /* exclusive; NULL for now */
    const char *contains;
    const char *const *sources;
    size_t source_count;
    const char *const *veracities;
    size_t veracity_count;
    const char *const *projects;
    size_t project_count;
    const char *const *meta_keys; /* exact match on metadata */
    const char *const *meta_values;
    size_t meta_count;
    double min_importance;
    int include_invalidated;
    int limit;
    int offset;
    int ascending;
} qc_list_filter;

/* Error text of the last failed call on this thread, for messages. */
const char *qc_store_error(void);

/* Opens or creates the file (mode 600) and brings its schema to this binary's version. Refuses a
 * file written by a newer qc-memory instead of changing it. */
int qc_store_open(const char *path, qc_memory_store **out);
void qc_store_close(qc_memory_store *store);
int qc_store_schema_version(qc_memory_store *store);

/* m->id is ignored; a new id is written to id_out. created_at NULL means now. */
int qc_store_put(qc_memory_store *store, const qc_memory *m, char id_out[QC_MEMORY_ID_LEN + 1]);
/* Inserts with the given id and created_at (import). Returns 1 when the id already existed and
 * replace is 0. */
int qc_store_put_exact(qc_memory_store *store, const qc_memory *m, int replace);

/* Keyword search, valid memories only, ranked by fts_weight * text match + importance_weight *
 * importance. Returns 0 with an empty list when the query has no searchable words. */
int qc_store_search(qc_memory_store *store, const char *query, int limit, double fts_weight, double importance_weight,
                    qc_memory_list *out);

/* 0 found, 1 not found, -1 error. */
int qc_store_get(qc_memory_store *store, const char *id, qc_memory *out);
/* content and importance optional (NULL, or importance < 0). 1 when not found. */
int qc_store_update(qc_memory_store *store, const char *id, const char *content, double importance);
/* replacement may be NULL; 1 when the memory or the replacement is not found. */
int qc_store_invalidate(qc_memory_store *store, const char *id, const char *replacement);
/* 1 when not found. */
int qc_store_forget(qc_memory_store *store, const char *id);

int qc_store_list(qc_memory_store *store, const qc_list_filter *filter, qc_memory_list *out);
/* Every memory, oldest first, invalidated ones included (export). */
int qc_store_all(qc_memory_store *store, qc_memory_list *out);

typedef struct {
    long total;
    long valid;
    long invalidated;
    char oldest[32];
    char newest[32];
} qc_store_stats;
int qc_store_stats_get(qc_memory_store *store, qc_store_stats *out);

void qc_memory_free(qc_memory *m);
void qc_memory_list_free(qc_memory_list *list);

#endif
