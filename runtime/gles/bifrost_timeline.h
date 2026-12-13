/* BIFROST_TIMELINE=file: timestamps of the stages of each frame on the three threads (game,
 * display lists, GL), written to file at exit as "ns,event,arg" lines. */
#pragma once
#include <stdint.h>
enum {
    TL_ENQUEUE = 1,   /* game: sceGeListEnQueue (arg: list id) */
    TL_SYNC_IN,       /* game: sceGeListSync entered (arg: list id) */
    TL_SYNC_OUT,      /* game: sceGeListSync returns */
    TL_FLIP,          /* game: sceDisplaySetFrameBuf (arg: frame) */
    TL_PRESENT_WAIT,  /* game: waited for the presents before it, done */
    TL_LIST_IN,       /* list thread: starts a list (arg: id) */
    TL_LIST_OUT,      /* list thread: finished it */
    TL_SWAP_REC,      /* list thread: recorded a swap */
    TL_SWAP_WAITED,   /* list thread: the GL thread had caught up */
    TL_GL_SWAP_IN,    /* GL thread: SDL_GL_SwapWindow called */
    TL_GL_SWAP_OUT,   /* GL thread: it returned */
};
void bifrost_tl(int ev, uint32_t arg);
void bifrost_tl_write(void);
