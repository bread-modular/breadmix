/* session_private.h - shared by the files of src/session/ only. */
#ifndef BM_SESSION_PRIVATE_H
#define BM_SESSION_PRIVATE_H

#include "breadmix/bm_types.h"

#define BM_SESSION_FILE      "session.json"
#define BM_TAKE_NAME_FILE    "name.json"
#define BM_SESSION_FORMAT    1
#define BM_SESSION_MAX_BYTES (4u * 1024u * 1024u)
#define BM_SESSION_MIN_RATE  1
#define BM_SESSION_MAX_RATE  768000
/* Leaves room above the highest id for every id still to be given out. */
#define BM_SESSION_MAX_ID    0x7FFFFFFF

/* The last part of a path, cut to a name. */
void bm_session_base_name(const char *dir, char out[BM_NAME_LEN]);

/* 0 unless name is a canonical numbered take directory. */
uint32_t bm_session_take_number(const char *name);

#endif /* BM_SESSION_PRIVATE_H */
