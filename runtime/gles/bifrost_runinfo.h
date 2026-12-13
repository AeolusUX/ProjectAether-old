/* What a run was: written next to the --perf-csv log, so two runs can be compared knowingly. */
#pragma once
#include <stdint.h>
#include <stdio.h>
/* writes <perf_csv minus .csv>-run.txt: executable and --input hashes, arguments, settings as given
 * and as they took effect; ended != 0 adds where the run stopped */
void bifrost_runinfo_write(const char *perf_csv, int ended, uint64_t frames, uint64_t virtual_us, uint64_t host_us);
/* settings in effect, "name=value" lines, from the files that own them */
void bifrost_effective_gpu(FILE *f);
void bifrost_effective_display(FILE *f);
void bifrost_effective_audio(FILE *f);
/* drawing counters tagged with the frame they belong to: on the thread that draws, after its lists */
void rt_frames_ge_snapshot(uint64_t frame);
/* queues that snapshot behind the frame's lists and present; does not wait */
void bifrost_ge_frame_end(uint64_t frame);
void bifrost_ge_wait_idle(void);
uint64_t rt_audio_underruns(void);
extern uint64_t bifrost_movie_pictures;
