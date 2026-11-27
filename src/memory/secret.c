#include "secret.h"

#include <ctype.h>
#include <stddef.h>
#include <string.h>
#include <strings.h>

typedef struct {
    const char *prefix;
    size_t min_tail; /* characters of [A-Za-z0-9_-] after the prefix */
    const char *what;
} token_prefix;

/* Shapes of well-known keys. sk- covers Anthropic and OpenAI style keys. */
static const token_prefix PREFIXES[] = {
    { "sk-", 20, "an API key" },          { "ghp_", 30, "a GitHub token" },     { "gho_", 30, "a GitHub token" },
    { "ghu_", 30, "a GitHub token" },     { "ghs_", 30, "a GitHub token" },     { "github_pat_", 30, "a GitHub token" },
    { "glpat-", 20, "a GitLab token" },   { "xoxb-", 20, "a Slack token" },      { "xoxp-", 20, "a Slack token" },
    { "AKIA", 16, "an AWS access key" }, { "AIza", 30, "a Google API key" },
};

static const char *const SECRET_WORDS[] = { "password", "passwd", "secret", "token", "api_key", "apikey", "api-key" };

static int token_char(int c)
{
    return isalnum(c) || c == '_' || c == '-';
}

/* Characters of a generated token run. '/' and '-' end a run, so paths and kebab-case names are
 * looked at piece by piece. */
static int b64_char(int c)
{
    return isalnum(c) || c == '+' || c == '=' || c == '_';
}

/* A long run that mixes upper case, lower case and digits looks like a generated token. A run of
 * hex digits only (a commit id, a checksum) does not. */
static int looks_generated(const char *start, size_t len)
{
    if (len < 32) {
        return 0;
    }
    int upper = 0;
    int lower = 0;
    int digit = 0;
    int hex_only = 1;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)start[i];
        upper |= isupper(c) != 0;
        lower |= islower(c) != 0;
        digit |= isdigit(c) != 0;
        hex_only &= isxdigit(c) != 0;
    }
    return !hex_only && upper && lower && digit;
}

/* password=..., token: ..., api_key "..." with a value that is not a path or a placeholder. */
static int assigned_secret(const char *text)
{
    for (const char *p = text; *p != '\0'; p++) {
        for (size_t w = 0; w < sizeof SECRET_WORDS / sizeof SECRET_WORDS[0]; w++) {
            size_t wl = strlen(SECRET_WORDS[w]);
            if (strncasecmp(p, SECRET_WORDS[w], wl) != 0 || (p > text && token_char((unsigned char)p[-1]))) {
                continue;
            }
            const char *q = p + wl;
            while (*q == ' ' || *q == '"' || *q == '\'') {
                q++;
            }
            if (*q != '=' && *q != ':') {
                continue;
            }
            q++;
            while (*q == ' ' || *q == '"' || *q == '\'') {
                q++;
            }
            const char *v = q;
            while (*q != '\0' && !isspace((unsigned char)*q) && *q != '"' && *q != '\'' && *q != ',' && *q != ';') {
                q++;
            }
            size_t len = (size_t)(q - v);
            if (len >= 8 && v[0] != '~' && v[0] != '/' && v[0] != '.' && v[0] != '$' && v[0] != '<'
                && strncasecmp(v, "http", 4) != 0) {
                return 1;
            }
        }
    }
    return 0;
}

const char *qc_secret_reason(const char *text)
{
    if (strstr(text, "-----BEGIN") != NULL && strstr(text, "PRIVATE KEY") != NULL) {
        return "a private key";
    }
    for (const char *p = text; *p != '\0'; p++) {
        if (p > text && token_char((unsigned char)p[-1])) {
            continue;
        }
        for (size_t i = 0; i < sizeof PREFIXES / sizeof PREFIXES[0]; i++) {
            size_t pl = strlen(PREFIXES[i].prefix);
            if (strncmp(p, PREFIXES[i].prefix, pl) != 0) {
                continue;
            }
            size_t tail = 0;
            while (token_char((unsigned char)p[pl + tail])) {
                tail++;
            }
            if (tail >= PREFIXES[i].min_tail) {
                return PREFIXES[i].what;
            }
        }
    }
    for (const char *p = text; *p != '\0';) {
        if (!b64_char((unsigned char)*p)) {
            p++;
            continue;
        }
        const char *start = p;
        while (b64_char((unsigned char)*p)) {
            p++;
        }
        if (looks_generated(start, (size_t)(p - start))) {
            return "a long token";
        }
    }
    if (assigned_secret(text)) {
        return "a password or token";
    }
    return NULL;
}
