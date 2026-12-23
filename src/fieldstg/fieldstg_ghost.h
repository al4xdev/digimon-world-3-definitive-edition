#ifndef FIELDSTG_GHOST_H
#define FIELDSTG_GHOST_H

#define FIELDSTG_GHOST_MAX_COUNT 5

typedef struct FieldstgGhostSample {
    int x;
    int y;
    int dir;
    unsigned int timestamp;
    unsigned int frame_file;
    int frame_x;
    int frame_y;
} FieldstgGhostSample;
typedef char FieldstgGhostSampleMustBe28Bytes[(sizeof(FieldstgGhostSample) == 28) ? 1 : -1];
typedef struct FieldstgGhostConfig {
    int enabled;
    int actor_id;
    int x;
    int y;
    int dir;
} FieldstgGhostConfig;

#ifdef PC_PORT
void fieldstg_ghost_reset(void);
void fieldstg_ghost_set(const FieldstgGhostConfig *config);
int fieldstg_ghost_get_local_snapshot(FieldstgGhostConfig *snapshot);

int fieldstg_ghost_get_recording_count(void);
int fieldstg_ghost_get_sample(int index, FieldstgGhostSample *sample);
int fieldstg_ghost_playback_start(void);
void fieldstg_ghost_playback_stop(void);
void fieldstg_ghost_playback_update(void);
int fieldstg_ghost_get_playback_count(void);
int fieldstg_ghost_get_playback_sample_at(int ghost_index, FieldstgGhostSample *sample, int *track_slot);
int fieldstg_ghost_get_playback_sample(FieldstgGhostSample *sample);
#ifdef PSXSTACK_SDL
int render_gpu_active(void);
const char *render_gpu_describe(void);
#endif
#endif

#endif
