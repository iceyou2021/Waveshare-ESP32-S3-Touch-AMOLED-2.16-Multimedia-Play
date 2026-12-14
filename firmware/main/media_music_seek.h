#pragma once
#include <stdint.h>
#include "audio_stream_io.h"

// Takes ownership of file only on success. Positions lazily in the audio task.
audio_stream_io_handle_t media_music_seek_stream(FILE *file, bool mp3, uint32_t position_ms,
                                                bool (*active)(void), void (*set_skip)(int64_t));
