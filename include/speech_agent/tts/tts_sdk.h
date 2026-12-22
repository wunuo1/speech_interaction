#ifndef TTS_SDK_H
#define TTS_SDK_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

// Error codes
#define SA_OK                    0
#define SA_ERR_INVALID_PARAM    -1
#define SA_ERR_NOT_INITIALIZED  -2
#define SA_ERR_AUTH_FAILED      -3
#define SA_ERR_ENGINE_BUSY      -4
#define SA_ERR_ENGINE_INIT      -5
#define SA_ERR_ENGINE_FAILED    -6
#define SA_ERR_TEXT_EMPTY       -7
#define SA_ERR_CONFIG_LOAD      -8
#define SA_ERR_THREAD_CREATE    -9

// NOTE: sa_config_t / sa_init / sa_destroy 与 ASR SDK 同名，本包只通过
// bootstrap 调它们，这里不再重复声明（否则与 asr_sdk.h 冲突）。

// TTS session
typedef void (*sa_tts_callback_t)(const void* pcm_data, size_t pcm_len, int is_end, void* user_data);
typedef struct sa_tts_handle_t* sa_tts_handle;

typedef struct {
    const char* vcn;
    int speed;
    int pitch;
    int volume;
} sa_tts_params;

int  sa_tts_create(sa_tts_handle* handle, sa_tts_callback_t callback, void* user_data);
int  sa_tts_synthesize(sa_tts_handle handle, const char* text, const sa_tts_params* params);
void sa_tts_destroy(sa_tts_handle handle);

#ifdef __cplusplus
}
#endif
#endif
