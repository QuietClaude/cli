#ifndef QC_MEMORY_SECRET_H
#define QC_MEMORY_SECRET_H

/* Returns NULL when text looks safe to keep, else a short reason ("a private key", "an API key").
 * A memory store is a plain file the model reads back into every session, so keys, tokens and
 * passwords must never land in it. Paths to where a secret lives are fine. */
const char *qc_secret_reason(const char *text);

#endif
