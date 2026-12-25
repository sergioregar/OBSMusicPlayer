#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef void (*obsmp_pcm_cb_t)(const float *samples, uint32_t frames, uint16_t channels,
                               uint32_t sample_rate);

bool obsmp_init(void);
void obsmp_shutdown(void);
void obsmp_free_string(char *ptr);
void obsmp_set_pcm_callback(obsmp_pcm_cb_t cb);

char *obsmp_search(const char *query);
char *obsmp_play_track(const char *track_json);
char *obsmp_enqueue_track(const char *track_json);
char *obsmp_get_queue(void);
bool obsmp_queue_remove(size_t index);
bool obsmp_queue_move(size_t from_index, size_t to_index);
bool obsmp_queue_play_index(size_t index);
void obsmp_queue_clear(void);

void obsmp_toggle_pause(void);
void obsmp_stop(void);
bool obsmp_next(void);
bool obsmp_prev(void);
void obsmp_seek(double target_sec);
void obsmp_set_volume(float volume);
void obsmp_set_speaker_enabled(bool enabled);
void obsmp_set_loop_mode(uint8_t mode);
char *obsmp_list_output_devices(void);
void obsmp_set_output_device(const char *device_name);

char *obsmp_get_state(void);
char *obsmp_check_update(const char *skipped_version);

#ifdef __cplusplus
}
#endif
