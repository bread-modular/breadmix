/*
 * session_stub.c - STUB.  Phase (d) replaces this file (and adds others in
 * this directory) with session save / load.
 */
#include "breadmix/bm_session.h"

int bm_session_create(const char *session_dir, const bm_model *model)
{
    (void)session_dir;
    (void)model;
    return BM_ERR_NOT_IMPLEMENTED;
}

int bm_session_save(const char *session_dir, const bm_model *model)
{
    (void)session_dir;
    (void)model;
    return BM_ERR_NOT_IMPLEMENTED;
}

int bm_session_load(const char *session_dir, bm_model *model)
{
    (void)session_dir;
    (void)model;
    return BM_ERR_NOT_IMPLEMENTED;
}

int bm_session_list(const char *root, bm_session_entry *out, int max)
{
    (void)root;
    (void)out;
    (void)max;
    return BM_ERR_NOT_IMPLEMENTED;
}

int bm_session_list_takes(const char *session_dir, bm_take_entry *out, int max)
{
    (void)session_dir;
    (void)out;
    (void)max;
    return BM_ERR_NOT_IMPLEMENTED;
}
