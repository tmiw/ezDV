/*
 * This file is part of the ezDV project (https://github.com/tmiw/ezDV).
 * Copyright (c) 2026 Mooneer Salem
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, version 3.
 *
 * This program is distributed in the hope that it will be useful, but
 * WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the GNU
 * General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program. If not, see <http://www.gnu.org/licenses/>.
 */

#include <algorithm>
#include <atomic>
#include <cassert>
#include <cstdio>
#include <cstring>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_heap_caps.h"
#include "esp_log.h"

#include "RadeVerify.h"

extern "C"
{
#include "lpcnet.h"
}

#define CURRENT_LOG_TAG ("RadeVerify")
#define MAX_FRAMES (6000) /* 60 s of 10 ms frames */

// Only the features loss.py compares (the first 20 of NB_TOTAL_FEATURES) are
// kept, to fit both recordings in PSRAM; the rest are sent as zeros.
#define KEPT_FEATURES (20)

namespace ezdv
{

namespace audio
{

namespace RadeVerify
{

namespace
{

struct Recording
{
    float* frames = nullptr; // in PSRAM
    std::atomic<int> num {0};
    std::atomic<int> overflow {0};
    std::atomic<bool> on {false};
};

Recording Recordings_[2];
const char* Names_[2] = { "TX", "RX" };

}

void Start(Which which)
{
    // Both at once, while there's PSRAM for them.
    for (auto& rec : Recordings_)
    {
        if (rec.frames == nullptr)
        {
            rec.frames = (float*)heap_caps_malloc(MAX_FRAMES * KEPT_FEATURES * sizeof(float), MALLOC_CAP_SPIRAM);
            assert(rec.frames != nullptr);
        }
    }
    Recording& r = Recordings_[which];
    r.num = 0;
    r.overflow = 0;
    r.on = true;
    ESP_LOGI(CURRENT_LOG_TAG, "recording %s features", Names_[which]);
}

void Record(Which which, const float* frames, int numFrames)
{
    Recording& r = Recordings_[which];
    if (!r.on)
    {
        return;
    }
    for (int i = 0; i < numFrames; i++)
    {
        int n = r.num;
        if (n >= MAX_FRAMES)
        {
            r.overflow++;
            continue;
        }
        memcpy(&r.frames[n * KEPT_FEATURES], &frames[i * NB_TOTAL_FEATURES], KEPT_FEATURES * sizeof(float));
        r.num = n + 1;
    }
}

#define MAX_MODEM_SAMPLES (40 * 8000)
namespace
{
short* Modem_ = nullptr;
int ModemLen_ = 0;
}

void RecordModem(const short* samples, int n)
{
    if (Modem_ == nullptr)
    {
        if (ModemLen_ < 0) return;
        Modem_ = (short*)heap_caps_malloc(MAX_MODEM_SAMPLES * sizeof(short), MALLOC_CAP_SPIRAM);
        if (Modem_ == nullptr)
        {
            ESP_LOGW(CURRENT_LOG_TAG, "no PSRAM for the demodulator's input");
            ModemLen_ = -1;
            return;
        }
    }
    n = std::min(n, MAX_MODEM_SAMPLES - ModemLen_);
    if (n <= 0) return;
    memcpy(&Modem_[ModemLen_], samples, n * sizeof(short));
    ModemLen_ += n;
}

void DumpModem()
{
    static const char tab[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    if (Modem_ == nullptr) return;
    const uint8_t* d = (const uint8_t*)Modem_;
    size_t len = ModemLen_ * sizeof(short);
    char line[4 * 192 / 3 + 1];
    for (size_t off = 0; off < len; off += 192)
    {
        size_t n = std::min(len - off, (size_t)192), o = 0;
        for (size_t i = 0; i < n; i += 3)
        {
            uint32_t v = d[off + i] << 16 | (i + 1 < n ? d[off + i + 1] << 8 : 0) | (i + 2 < n ? d[off + i + 2] : 0);
            line[o++] = tab[v >> 18 & 63];
            line[o++] = tab[v >> 12 & 63];
            line[o++] = i + 1 < n ? tab[v >> 6 & 63] : '=';
            line[o++] = i + 2 < n ? tab[v & 63] : '=';
        }
        line[o] = 0;
        printf("PCM MODEM %s\n", line);
        if ((off / 192) % 64 == 63) vTaskDelay(1);
    }
    printf("PCM MODEM END %d\n", ModemLen_);
    fflush(stdout);
}

int NumFrames(Which which)
{
    return Recordings_[which].num;
}

void Dump(Which which)
{
    static const char tab[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    Recording& r = Recordings_[which];
    r.on = false;
    size_t len = r.num * NB_TOTAL_FEATURES * sizeof(float);
    ESP_LOGI(CURRENT_LOG_TAG, "%s: %d frames (%d past the end not kept); sending", Names_[which], (int)r.num, (int)r.overflow);

    char line[4 * 192 / 3 + 1];
    for (size_t off = 0; off < len; off += 192)
    {
        // This line's bytes of the full (NB_TOTAL_FEATURES) frames.
        uint8_t data[192];
        size_t n = len - off < 192 ? len - off : 192, o = 0;
        for (size_t i = 0; i < n; i++)
        {
            size_t b = off + i, frame = b / (NB_TOTAL_FEATURES * sizeof(float)), inFrame = b % (NB_TOTAL_FEATURES * sizeof(float));
            data[i] = inFrame < KEPT_FEATURES * sizeof(float) ? ((const uint8_t*)&r.frames[frame * KEPT_FEATURES])[inFrame] : 0;
        }
        for (size_t i = 0; i < n; i += 3)
        {
            uint32_t v = data[i] << 16 | (i + 1 < n ? data[i + 1] << 8 : 0) | (i + 2 < n ? data[i + 2] : 0);
            line[o++] = tab[v >> 18 & 63];
            line[o++] = tab[v >> 12 & 63];
            line[o++] = i + 1 < n ? tab[v >> 6 & 63] : '=';
            line[o++] = i + 2 < n ? tab[v & 63] : '=';
        }
        line[o] = 0;
        printf("FEAT %s %s\n", Names_[which], line);
        if ((off / 192) % 64 == 63) vTaskDelay(1);
    }
    printf("FEAT %s END %d\n", Names_[which], (int)r.num);
    fflush(stdout);
}

}

}

}
