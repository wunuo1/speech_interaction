// Copyright (c) 2024，D-Robotics.
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#include "speech_agent/audio/alsa_capture.h"

#include <stdio.h>
#include <time.h>

#include "speech_agent/common/utils.h"

/*
 * static variables
 */
static snd_output_t *log;
static int dump_hw_params = 0;

/*
 * functions
 */
static void xrun(snd_pcm_t *handle, int stream) {
  snd_pcm_status_t *status;

  snd_pcm_status_alloca(&status);
  int err = snd_pcm_status(handle, status);
  if (err < 0) {
    fprintf(stderr, "status error: %s\n", snd_strerror(err));
    return;
  }

  snd_pcm_state_t state = snd_pcm_status_get_state(status);

  switch (state) {
    case SND_PCM_STATE_XRUN: {
      struct timespec now, trigger_ts;
      double elapsed_ms;

      clock_gettime(CLOCK_REALTIME, &now);
      snd_pcm_status_get_trigger_htstamp(status, &trigger_ts);
      elapsed_ms = (now.tv_sec - trigger_ts.tv_sec) * 1000.0 +
                   (now.tv_nsec - trigger_ts.tv_nsec) / 1000000.0;
      if (elapsed_ms < 0.0) elapsed_ms = 0.0;

      fprintf(stderr, "%s!!! (at least %.3f ms long)\n",
            stream == SND_PCM_STREAM_PLAYBACK ? "underrun" : "overrun",
            elapsed_ms);
      fprintf(stderr, "Status:\n");
      if (dump_hw_params) snd_pcm_status_dump(status, log);
      err = snd_pcm_prepare(handle);
      if (err < 0) {
        fprintf(stderr, "xrun: prepare error: %s\n", snd_strerror(err));
      }
      break;
    }

    case SND_PCM_STATE_DRAINING:
      fprintf(stderr, "Status(DRAINING):\n");
      if (dump_hw_params) snd_pcm_status_dump(status, log);
      if (stream == SND_PCM_STREAM_CAPTURE) {
        fprintf(stderr, "capture stream format change? attempting recover...\n");
        err = snd_pcm_prepare(handle);
        if (err < 0) {
          fprintf(stderr, "xrun(DRAINING): prepare error: %s\n", snd_strerror(err));
        }
        break;
      }
      /* for playback stream, fall through to print status and state */

    default:
      fprintf(stderr, "Status(R/W):\n");
      if (dump_hw_params) snd_pcm_status_dump(status, log);
      fprintf(stderr, "read/write error, state = %s\n",
              snd_pcm_state_name(state));
      break;
  }
}

void alsa_device_debug_enable(int enable) {
  int err;

  if ((dump_hw_params && enable) || (!dump_hw_params && !enable)) return;

  if (enable) {
    err = snd_output_stdio_attach(&log, stderr, 0);
    assert(err >= 0);
    printf("err(%d)\n", err);
  } else {
    snd_output_close(log);
  }

  dump_hw_params = enable ? 1 : 0;
}

/* 主动停止标记：用 snd_pcm_drop() 打断阻塞读时，read 会返回 -EBADFD 等错误，
 * 那属于正常停止流程，不应打印成错误。 */
static int g_alsa_stopping = 0;

void alsa_device_set_stopping(int stopping) { g_alsa_stopping = stopping; }

alsa_device_t *alsa_device_allocate(void) {
  alsa_device_t *adev =
    reinterpret_cast<alsa_device_t *>(calloc(1, sizeof(alsa_device_t)));

  trace_in();

  if (!adev) {
    fprintf(stderr, "%s allocate for alsa_device_t failed\n", __func__);
    return NULL;
  }

  // set default values for alsa device
  adev->handle = NULL;  // allocated by snd_pcm_open
  adev->name =  const_cast<char *>("default");
  adev->format = SND_PCM_FORMAT_S16;
  adev->direct = SND_PCM_STREAM_PLAYBACK;
  adev->rate = 48000;
  adev->channels = 2;
  adev->buffer_time = 0;
  adev->period_time = 0;
  adev->nperiods = 4;  // default periods number (4)
  adev->mode = 0;

  trace_out();

  return adev;
}

static int setup_pcm_params(alsa_device_t *adev, snd_pcm_hw_params_t *params,
                            snd_pcm_access_t access) {
  unsigned int rrate;
  int err;

  /* set the interleaved read/write format */
  err = snd_pcm_hw_params_set_access(adev->handle, params, access);
  if (err < 0) {
    fprintf(stderr, "Access type not available for playback: %s\n",
            snd_strerror(err));
    return err;
  }

  /* set the sample format */
  err = snd_pcm_hw_params_set_format(adev->handle, params, adev->format);
  if (err < 0) {
    fprintf(stderr, "Sample format not available for playback: %s\n",
            snd_strerror(err));
    return err;
  }

  /* set the count of channels */
  err = snd_pcm_hw_params_set_channels(adev->handle, params, adev->channels);
  if (err < 0) {
    fprintf(stderr, "Channels count (%i) not available for playbacks: %s\n",
            adev->channels, snd_strerror(err));
    return err;
  }

  /* set the stream rate */
  rrate = adev->rate;
  err = snd_pcm_hw_params_set_rate(adev->handle, params, adev->rate, 0);
  if (err < 0) {
    fprintf(stderr, "Rate %iHz not available for playback: %s\n", adev->rate,
            snd_strerror(err));
    return err;
  }
  if (rrate != adev->rate) {
    fprintf(stderr, "Rate doesn't match (requested %iHz, get %iHz, err %d)\n",
            adev->rate, rrate, err);
    return -EINVAL;
  }
  printf("Rate set to %iHz (requested %iHz)\n", rrate, adev->rate);

  return 0;
}

static int setup_buffer_params(alsa_device_t *adev, snd_pcm_hw_params_t *params) {
  snd_pcm_uframes_t period_size_min, period_size_max;
  snd_pcm_uframes_t buffer_size_min, buffer_size_max;
  int err;

  err = snd_pcm_hw_params_get_buffer_size_min(params, &buffer_size_min);
  err = snd_pcm_hw_params_get_buffer_size_max(params, &buffer_size_max);
  err = snd_pcm_hw_params_get_period_size_min(params, &period_size_min, NULL);
  err = snd_pcm_hw_params_get_period_size_max(params, &period_size_max, NULL);
  printf("hw params: buffer_size [%lu, %lu], period_size [%lu, %lu]\n",
         buffer_size_min, buffer_size_max, period_size_min, period_size_max);

  if (adev->period_size > 0) {
    printf("Requested period size %lu frames\n", adev->period_size);
    err = snd_pcm_hw_params_set_period_size_near(adev->handle, params,
                                                 &adev->period_size, NULL);
    if (err < 0) {
      fprintf(stderr, "Failed to set period size %lu frames for playback: %s\n",
              adev->period_size, snd_strerror(err));
      return err;
    }
  }

  if (adev->buffer_time > 0) {
    printf("Requested buffer time %u us\n", adev->buffer_time);
    err = snd_pcm_hw_params_set_buffer_time_near(adev->handle, params,
                                                 &adev->buffer_time, NULL);
    if (err < 0) {
      fprintf(stderr, "Failed to set buffer time %u us for playback: %s\n",
              adev->buffer_time, snd_strerror(err));
      return err;
    }
  }

  if (adev->period_time > 0) {
    printf("Requested period time %u us\n", adev->period_time);
    err = snd_pcm_hw_params_set_period_time_near(adev->handle, params,
                                                 &adev->period_time, NULL);
    if (err < 0) {
      fprintf(stderr, "Failed to set period time %u us for playback: %s\n",
              adev->period_time, snd_strerror(err));
      return err;
    }
  }

  if (!adev->buffer_time && !adev->period_time && !adev->period_size) {
    adev->buffer_size = buffer_size_max;
    if (!adev->period_time)
      adev->buffer_size = adev->buffer_size - (adev->buffer_size % adev->nperiods);
    printf("Fallback to max buffer size %lu\n", adev->buffer_size);
    err = snd_pcm_hw_params_set_buffer_size_near(adev->handle, params,
                                                 &adev->buffer_size);
    if (err < 0) {
      fprintf(stderr, "Failed to set buffer size %lu for playback: %s\n",
              adev->buffer_size, snd_strerror(err));
      return err;
    }
  }

  if (!adev->buffer_time || !adev->period_time) {
    printf("Periods = %u\n", adev->nperiods);
    err = snd_pcm_hw_params_set_periods_near(adev->handle, params, &adev->nperiods,
                                             NULL);
    if (err < 0) {
      fprintf(stderr, "Failed to set nperiods %u for playback: %s\n",
              adev->nperiods, snd_strerror(err));
      return err;
    }
  }

  return 0;
}

static int apply_and_verify_params(alsa_device_t *adev, snd_pcm_hw_params_t *params) {
  int err = snd_pcm_hw_params(adev->handle, params);
  if (err < 0) {
    fprintf(stderr, "Unable to set hw params for playback: %s\n",
            snd_strerror(err));
    return err;
  }

  if (dump_hw_params) {
    fprintf(stderr, "Applied HW Params of device \"%s\":\n",
            snd_pcm_name(adev->handle));
    fprintf(stderr, "--------------------\n");
    snd_pcm_hw_params_dump(params, log);
    fprintf(stderr, "--------------------\n");
  }

  snd_pcm_hw_params_get_buffer_size(params, &adev->buffer_size);
  snd_pcm_hw_params_get_period_size(params, &adev->period_size, NULL);
  printf("was set period_size = %lu\n", adev->period_size);
  printf("was set buffer_size = %lu\n", adev->buffer_size);

  if (2 * adev->period_size > adev->buffer_size) {
    fprintf(stderr, "buffer to small, could not use\n");
    return -EINVAL;
  }

  return 0;
}

static int set_hwparams(alsa_device_t *adev, snd_pcm_hw_params_t *params,
                        snd_pcm_access_t access) {
  int err;

  trace_in();

  if (!adev || !adev->handle) return -EINVAL;

  err = snd_pcm_hw_params_any(adev->handle, params);
  if (err < 0) {
    fprintf(stderr,
            "Broken configuration for playback: no configurations available: %s\n",
            snd_strerror(err));
    return err;
  }

  if (dump_hw_params) {
    fprintf(stderr, "HW Params of device \"%s\":\n", snd_pcm_name(adev->handle));
    fprintf(stderr, "--------------------\n");
    snd_pcm_hw_params_dump(params, log);
    fprintf(stderr, "--------------------\n");
  }

  err = setup_pcm_params(adev, params, access);
  if (err < 0) return err;

  err = setup_buffer_params(adev, params);
  if (err < 0) return err;

  err = apply_and_verify_params(adev, params);
  if (err < 0) return err;

  trace_out();

  return 0;
}

static int set_swparams(alsa_device_t *adev, snd_pcm_sw_params_t *swparams) {
  int err;

  // printf("do nothing for alsa swparams. but just use default params\n");
  /* do nothing for software params first */
  // return 0;

  trace_in();

  if (!adev || !adev->handle) return -EINVAL;

  snd_pcm_t *handle = adev->handle;

  /* get the current swparams */
  err = snd_pcm_sw_params_current(handle, swparams);
  if (err < 0) {
    fprintf(stderr, "Unable to determine current swparams for playback: %s\n",
            snd_strerror(err));
    return err;
  }

  /* start the transfer when a buffer is full */
  if (adev->direct == SND_PCM_STREAM_PLAYBACK) {
    err = snd_pcm_sw_params_set_start_threshold(handle, swparams,
                                                adev->buffer_size);
    if (err < 0) {
      fprintf(stderr, "Unable to set start threshold mode for playback: %s\n",
              snd_strerror(err));
      return err;
    }
  } else {
    err = snd_pcm_sw_params_set_start_threshold(handle, swparams, 1);
    if (err < 0) {
      fprintf(stderr, "Unable to set start threshold mode for playback: %s\n",
              snd_strerror(err));
      return err;
    }
  }

  /* allow the transfer when at least period_size frames can be processed */
  err = snd_pcm_sw_params_set_avail_min(handle, swparams, adev->period_size);
  if (err < 0) {
    fprintf(stderr, "Unable to set avail min for playback: %s\n",
            snd_strerror(err));
    return err;
  }

  /* write the parameters to the playback device */
  err = snd_pcm_sw_params(handle, swparams);
  if (err < 0) {
    fprintf(stderr, "Unable to set sw params for playback: %s\n",
            snd_strerror(err));
    return err;
  }

  trace_out();

  return 0;
}

int alsa_device_init(alsa_device_t *adev) {
  snd_pcm_hw_params_t *hwparams;
  snd_pcm_sw_params_t *swparams;
  int r;

  trace_in();

  if (!adev) return -EINVAL;

  printf("%s, snd_pcm_open. handle(%p), name(%s), direct(%d), mode(0)\n",
         __func__, adev->handle, adev->name, adev->direct);
  /* open speaker */
  r = snd_pcm_open(&adev->handle, adev->name, adev->direct, 0);
  if (r < 0) {
    fprintf(stderr, "%s snd_pcm_open %s failed\n", __func__, adev->name);
    goto err1;
  }

  printf("snd_pcm_open succeed. name(%s), handle(%p)\n", adev->name,
         adev->handle);

  /* pcm hwparams */
  if (snd_pcm_hw_params_malloc(&hwparams) < 0) {
    r = -ENOMEM;
    snd_pcm_close(adev->handle);
    goto err1;
  }

  r = set_hwparams(adev, hwparams, SND_PCM_ACCESS_RW_INTERLEAVED);
  if (r < 0) {
    fprintf(stderr, "Setting of hwparams failed: %s\n", snd_strerror(r));
    goto err2;
  }

  /* pcm swparams */
  if (snd_pcm_sw_params_malloc(&swparams) < 0) {
    r = -ENOMEM;
    goto err2;
  }

  r = set_swparams(adev, swparams);
  if (r < 0) {
    fprintf(stderr, "Setting of swparams failed: %s\n", snd_strerror(r));
    goto err3;
  }

  printf("%s. hwparams(%p), swparams(%p)\n", __func__, hwparams, swparams);
  snd_pcm_sw_params_free(swparams);
  snd_pcm_hw_params_free(hwparams);

  trace_out();

  return 0;

err3:
  snd_pcm_sw_params_free(swparams);
err2:
  snd_pcm_hw_params_free(hwparams);
  snd_pcm_close(adev->handle);

err1:
  return r;
}

int alsa_device_read(alsa_device_t *adev, void *buffer,
                     snd_pcm_uframes_t frames) {
  int rc;

  trace_in();

  if (!adev || !adev->handle) return -EINVAL;

#if 0
  printf("%s snd_pcm_readi begin. handle(%p), name(%s), frames(%d)\n",
    __func__, adev->handle, adev->name, static_cast<int>(frames));
#endif

  rc = snd_pcm_readi(adev->handle, buffer, frames);

  // printf("%s snd_pcm_readi done\n", __func__);
  if (g_alsa_stopping && rc < 0) {
    /* 主动 snd_pcm_drop() 打断读导致 -EBADFD/其他错误，属正常停止流程，不报错 */
    trace_out();
    return rc;
  }
  if (rc == -EPIPE) {
    /* EPIPE means overrun */
    fprintf(stderr, "%s overrun occurred\n", adev->name);
    xrun(adev->handle, SND_PCM_STREAM_CAPTURE);
  } else if (rc < 0) {
    fprintf(stderr, "%s error from readi: %d (%s)\n", adev->name, rc, snd_strerror(rc));
  } else {
    if (rc != static_cast<int>(frames)) {
      fprintf(stderr, "%s short read, read %d frames\n", adev->name, rc);
    }
  }

  trace_out();

  return rc;
}

int alsa_device_write(alsa_device_t *adev, void *buffer,
                      snd_pcm_uframes_t frames) {
  int rc;

  trace_in();

  if (!adev || !adev->handle) return -EINVAL;

#if 0
  printf("%s snd_pcm_writei begin. handle(%p), name(%s), frames(%d)\n",
    __func__, adev->handle, adev->name, static_cast<int>(frames));
#endif

  rc = snd_pcm_writei(adev->handle, buffer, frames);

  // printf("%s snd_pcm_writei done\n", __func__);

  if (rc == -EPIPE) {
    /* EPIPE means underrun */
    fprintf(stderr, "%s underrun occurred\n", adev->name);
    xrun(adev->handle, SND_PCM_STREAM_PLAYBACK);
  } else if (rc < 0) {
    fprintf(stderr, "%s error from writei: %d(%s)\n", adev->name, rc, snd_strerror(rc));
  } else {
    if (rc != static_cast<int>(frames)) {
      fprintf(stderr, "%s short read, write %d frames\n", adev->name, rc);
    }
  }

  trace_out();

  return rc;
}

void alsa_device_deinit(alsa_device_t *adev) {
  trace_in();

  if (!adev || !adev->handle) return;

  // 采集已由 RequestStop 中止，不对已停止的输入流执行 drain。
  snd_pcm_close(adev->handle);
  adev->handle = nullptr;

  trace_out();
}

void alsa_device_free(alsa_device_t *obj) {
  trace_in();

  if (obj) free(obj);

  trace_out();
}
