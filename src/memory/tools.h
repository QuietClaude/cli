#ifndef QC_MEMORY_TOOLS_H
#define QC_MEMORY_TOOLS_H

#include "store.h"
#include "vendor/cJSON.h"

/* The MCP tools of qc-memory. Names and argument names follow Mnemosyne's, so a user can move
 * between qc-memory and a Mnemosyne server without changing prompts. One row per tool in
 * tools.c; adding a tool is one row and one handler. */

/* Tool definitions for tools/list (a new array the caller frees). */
cJSON *qc_tools_list(void);

/* Runs a tool. Returns its JSON result (the caller frees it) and sets *is_error when the call
 * failed in a way the model should see; NULL for an unknown tool. */
cJSON *qc_tool_call(qc_memory_store *store, const char *name, const cJSON *args, int *is_error);

/* Shared with the command line. */
void qc_cut_utf8(const char *text, size_t max_bytes, char *out, size_t cap);

#endif
