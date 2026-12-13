/* Audio time stretch (see rt_stretch.c): 44.1 kHz stereo s16, one writer and one reader thread. */
#ifndef RT_STRETCH_H
#define RT_STRETCH_H
#include <stdint.h>
typedef struct {
    uint64_t sequences, spliced;  /* 30 ms pieces played; those that did not simply continue the one before */
    uint64_t gaps;                /* times the sound had to stop: nothing new for ST_STALL pieces */
    double tempo;                 /* now */
    double min_tempo;
} StretchStats;
void stretch_init(uint32_t target_frames);             /* the cushion to keep, in frames */
void stretch_put(const int16_t *s, uint32_t frames);   /* writer */
void stretch_get(int16_t *out, uint32_t frames);       /* reader; always fills out */
uint32_t stretch_fill(void);                           /* frames written and not yet played */
void stretch_stats(StretchStats *s);
#endif
