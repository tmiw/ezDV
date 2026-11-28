/* 
 * This file is part of the ezDV project (https://github.com/tmiw/ezDV).
 * Copyright (c) 2022 Mooneer Salem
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

#include <cstdio>
#include <cstring>

#include "FreeDVTask.h"
#if CONFIG_EZDV_RADE_VERIFY
#include "RadeVerify.h"
#include "driver/TLV320.h"
#endif // CONFIG_EZDV_RADE_VERIFY

#include "esp_dsp.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "codec2_math.h"

extern "C"
{
#include "rade_models.h"
}

#define USER_SAMPLES_PER_LOOP (USER_SAMPLE_RATE / 100)   /* 10 ms */
#define RADIO_SAMPLES_PER_LOOP (RADIO_SAMPLE_RATE / 100)
#define ANALOG_RESAMPLER_CUTOFF_HZ (3700)
#define ANALOG_RESAMPLER_TAPS (64)
#define CURRENT_LOG_TAG ("FreeDV")

namespace ezdv
{

namespace audio
{

FreeDVTask::FreeDVTask()
    : DVTask("FreeDVTask", 15, 30 * 1024, 0, 16, pdMS_TO_TICKS(10)) /* RADE V2 transmit uses about 22 KB */
    , AudioInput(2, 2)
    , models_(nullptr)
    , radeRx_(nullptr)
    , radeTx_(nullptr)
    , currentMode_(0)
    , isTransmitting_(false)
    , isEndingTransmit_(false)
    , isActive_(false)
    , analogUp_(RADIO_SAMPLE_RATE, USER_SAMPLE_RATE, ANALOG_RESAMPLER_CUTOFF_HZ, ANALOG_RESAMPLER_TAPS)
    , analogDown_(USER_SAMPLE_RATE, RADIO_SAMPLE_RATE, ANALOG_RESAMPLER_CUTOFF_HZ, ANALOG_RESAMPLER_TAPS)
#if CONFIG_EZDV_RADE_TX_SELF_TEST
    , selfTest_(SELF_TEST_WAITING)
    , selfTestStart_(0)
    , selfTestMicPos_(0)
    , selfTestModem_(nullptr)
    , selfTestModemLen_(0)
    , selfTestMic_(nullptr)
    , selfTestOut_(nullptr)
#endif // CONFIG_EZDV_RADE_TX_SELF_TEST
#if CONFIG_EZDV_RADE_VERIFY
    , verify_(VERIFY_WAITING)
    , verifyStart_(0)
    , verifySpeechPos_(0)
    , verifyModem_(nullptr)
    , verifyModemLen_(0)
    , verifyModemPos_(0)
    , verifyIn_(nullptr)
    , verifyOut_(nullptr)
    , verifyHeardSignal_(false)
    , verifyLastSync_(0)
#endif // CONFIG_EZDV_RADE_VERIFY
{
    registerMessageHandler(this, &FreeDVTask::onSetFreeDVMode_);
    registerMessageHandler(this, &FreeDVTask::onSetPTTState_);
    registerMessageHandler(this, &FreeDVTask::onRequestGetFreeDVMode_);
}

FreeDVTask::~FreeDVTask()
{
    stopRade_();
}

void FreeDVTask::onTaskStart_()
{
    isActive_ = true;
}

void FreeDVTask::onTaskSleep_()
{
    isActive_ = false;
    stopRade_();
}

void FreeDVTask::startRade_()
{
    models_ = rade_models_load();
    if (models_ == nullptr)
    {
        // Nothing to run RADE V2 with: carry on as for analog.
        ESP_LOGE(CURRENT_LOG_TAG, "could not load RADE V2's weights from the models partition");
        return;
    }
    if (isTransmitting_)
    {
        radeTx_ = new RadeTransmitter();
        assert(radeTx_ != nullptr);
    }
    else
    {
        radeRx_ = new RadeReceiver();
        assert(radeRx_ != nullptr);
    }
}

void FreeDVTask::stopRade_()
{
    delete radeRx_;
    radeRx_ = nullptr;
    delete radeTx_;
    radeTx_ = nullptr;
    if (models_ != nullptr)
    {
        rade_models_unload(models_);
        models_ = nullptr;
    }
}

#if CONFIG_EZDV_RADE_TX_SELF_TEST
extern const uint8_t selfTestMicStart_[] asm("_binary_rade_test_mic_s16_start");
extern const uint8_t selfTestMicEnd_[] asm("_binary_rade_test_mic_s16_end");

#define SELF_TEST_AFTER_BOOT_US (30 * 1000000LL)
#define SELF_TEST_FIFO_SAMPLES (3200)
#define SELF_TEST_MODEM_SAMPLES(micLen) ((micLen) / 2 + RADIO_SAMPLE_RATE) /* 8 kHz, plus a second for the end-of-over */

// The self-test's modem signal over the console, in base64 ("PCM <line>"
// ... "PCM END"), so that it can be decoded on the desktop.
static void PrintBase64_(const uint8_t* data, size_t len)
{
    static const char tab[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    char line[4 * 192 / 3 + 1];
    for (size_t off = 0; off < len; off += 192)
    {
        size_t n = len - off < 192 ? len - off : 192, o = 0;
        for (size_t i = 0; i < n; i += 3)
        {
            uint32_t v = data[off + i] << 16 | (i + 1 < n ? data[off + i + 1] << 8 : 0) | (i + 2 < n ? data[off + i + 2] : 0);
            line[o++] = tab[v >> 18 & 63];
            line[o++] = tab[v >> 12 & 63];
            line[o++] = i + 1 < n ? tab[v >> 6 & 63] : '=';
            line[o++] = i + 2 < n ? tab[v & 63] : '=';
        }
        line[o] = 0;
        printf("PCM %s\n", line);
        if ((off / 192) % 64 == 63) vTaskDelay(1);
    }
    printf("PCM END\n");
}

// See EZDV_RADE_TX_SELF_TEST. Returns true while it has the tick.
bool FreeDVTask::selfTestTick_()
{
    const short* mic = (const short*)selfTestMicStart_;
    size_t micLen = (selfTestMicEnd_ - selfTestMicStart_) / sizeof(short);

    if (selfTest_ == SELF_TEST_WAITING)
    {
        if (radeRx_ == nullptr || isTransmitting_ || esp_timer_get_time() < SELF_TEST_AFTER_BOOT_US)
        {
            return false;
        }
        ESP_LOGI(CURRENT_LOG_TAG, "self-test: transmitting %.1f s of mic audio into memory", micLen / (float)USER_SAMPLE_RATE);
        delete radeRx_;
        radeRx_ = nullptr;
        radeTx_ = new RadeTransmitter();
        assert(radeTx_ != nullptr);
        selfTestModem_ = (short*)heap_caps_malloc(SELF_TEST_MODEM_SAMPLES(micLen) * sizeof(short), MALLOC_CAP_SPIRAM);
        assert(selfTestModem_ != nullptr);
        selfTestMic_ = codec2_fifo_create(SELF_TEST_FIFO_SAMPLES);
        selfTestOut_ = codec2_fifo_create(SELF_TEST_FIFO_SAMPLES);
        assert(selfTestMic_ != nullptr && selfTestOut_ != nullptr);
        selfTestStart_ = esp_timer_get_time();
        selfTest_ = SELF_TEST_TRANSMITTING;
    }
    if (selfTest_ != SELF_TEST_TRANSMITTING)
    {
        return false;
    }

    // The mic at real time; the modem signal into memory.
    size_t due = (esp_timer_get_time() - selfTestStart_) * USER_SAMPLE_RATE / 1000000;
    while (selfTestMicPos_ < due && selfTestMicPos_ + USER_SAMPLES_PER_LOOP <= micLen && codec2_fifo_free(selfTestMic_) >= USER_SAMPLES_PER_LOOP)
    {
        codec2_fifo_write(selfTestMic_, (short*)&mic[selfTestMicPos_], USER_SAMPLES_PER_LOOP);
        selfTestMicPos_ += USER_SAMPLES_PER_LOOP;
    }
    if (selfTestMicPos_ + USER_SAMPLES_PER_LOOP > micLen)
    {
        radeTx_->finish();
    }
    radeTx_->process(selfTestMic_, selfTestOut_);
    int n = codec2_fifo_used(selfTestOut_);
    if (n > 0 && selfTestModemLen_ + n <= SELF_TEST_MODEM_SAMPLES(micLen))
    {
        codec2_fifo_read(selfTestOut_, &selfTestModem_[selfTestModemLen_], n);
        selfTestModemLen_ += n;
    }

    if (radeTx_->done())
    {
        ESP_LOGI(CURRENT_LOG_TAG, "self-test: %.1f s of modem signal in %.1f s; now receiving it", selfTestModemLen_ / (float)RADIO_SAMPLE_RATE,
                 (esp_timer_get_time() - selfTestStart_) / 1e6);
        delete radeTx_;
        radeTx_ = nullptr;
        codec2_fifo_destroy(selfTestMic_);
        codec2_fifo_destroy(selfTestOut_);
        PrintBase64_((const uint8_t*)selfTestModem_, selfTestModemLen_ * sizeof(short));
        RadeReceiver::SetTestSignal(selfTestModem_, selfTestModemLen_);
        radeRx_ = new RadeReceiver();
        assert(radeRx_ != nullptr);
        selfTest_ = SELF_TEST_DONE;
    }
    return true;
}
#endif // CONFIG_EZDV_RADE_TX_SELF_TEST

#if CONFIG_EZDV_RADE_VERIFY
extern const uint8_t verifySpeechStart_[] asm("_binary_rade_verify_speech_s16_start");
extern const uint8_t verifySpeechEnd_[] asm("_binary_rade_verify_speech_s16_end");

#if CONFIG_EZDV_RADE_VERIFY_TX
#define VERIFY_AFTER_BOOT_US (40 * 1000000LL)
#elif CONFIG_EZDV_RADE_VERIFY_RX
#define VERIFY_AFTER_BOOT_US (25 * 1000000LL)
#else
#define VERIFY_AFTER_BOOT_US (30 * 1000000LL)
#endif
#define VERIFY_FIFO_SAMPLES (3200)
#define VERIFY_MODEM_SAMPLES(speechLen) ((speechLen) / 2 + RADIO_SAMPLE_RATE) /* 8 kHz, plus a second for the end-of-over */
#define VERIFY_SILENCE_AFTER_SAMPLES (3 * RADIO_SAMPLE_RATE) /* loopback: silence received after the signal */
#define VERIFY_SYNC_LOST_US (3 * 1000000LL)  /* receiving board: the signal has gone once out of sync this long */
#define VERIFY_RX_TIMEOUT_US (300 * 1000000LL)

// See EZDV_RADE_VERIFY. Has every tick.
bool FreeDVTask::verifyTick_()
{
    const short* speech = (const short*)verifySpeechStart_;
    size_t speechLen = (verifySpeechEnd_ - verifySpeechStart_) / sizeof(short);
    int64_t now = esp_timer_get_time();

    if (verify_ == VERIFY_WAITING)
    {
        if (now < VERIFY_AFTER_BOOT_US)
        {
            return true;
        }
        stopRade_();
        models_ = rade_models_load();
        if (models_ == nullptr)
        {
            ESP_LOGE(CURRENT_LOG_TAG, "verify: could not load RADE V2's weights from the models partition");
            printf("VERIFY FAILED no models\n");
            verify_ = VERIFY_DONE;
            return true;
        }
        verifyStart_ = now;
#if CONFIG_EZDV_RADE_VERIFY_RX
        ESP_LOGI(CURRENT_LOG_TAG, "verify: receiving from the radio jack");
        radeRx_ = new RadeReceiver();
        assert(radeRx_ != nullptr);
        RadeVerify::Start(RadeVerify::RX);
        verify_ = VERIFY_RECEIVING;
#else
#if CONFIG_EZDV_RADE_VERIFY_TX
        ESP_LOGI(CURRENT_LOG_TAG, "verify: transmitting %.1f s of all.wav out of the radio jack", speechLen / (float)USER_SAMPLE_RATE);
#else
        ESP_LOGI(CURRENT_LOG_TAG, "verify: transmitting %.1f s of all.wav into memory", speechLen / (float)USER_SAMPLE_RATE);
#endif // CONFIG_EZDV_RADE_VERIFY_TX
        radeTx_ = new RadeTransmitter();
        assert(radeTx_ != nullptr);
        verifyIn_ = codec2_fifo_create(VERIFY_FIFO_SAMPLES);
        assert(verifyIn_ != nullptr);
#if CONFIG_EZDV_RADE_VERIFY_LOOPBACK
        verifyModem_ = (short*)heap_caps_malloc(VERIFY_MODEM_SAMPLES(speechLen) * sizeof(short), MALLOC_CAP_SPIRAM);
        verifyOut_ = codec2_fifo_create(VERIFY_FIFO_SAMPLES);
        assert(verifyModem_ != nullptr && verifyOut_ != nullptr);
#endif // CONFIG_EZDV_RADE_VERIFY_LOOPBACK
        RadeVerify::Start(RadeVerify::TX);
        verify_ = VERIFY_TRANSMITTING;
#endif // CONFIG_EZDV_RADE_VERIFY_RX
        ESP_LOGI(CURRENT_LOG_TAG, "verify: PSRAM free %d, internal RAM free %d", (int)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
                 (int)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
    }

    if (verify_ == VERIFY_TRANSMITTING)
    {
        // all.wav at real time, as from the mic.
        size_t due = (now - verifyStart_) * USER_SAMPLE_RATE / 1000000;
        while (verifySpeechPos_ < due && verifySpeechPos_ + USER_SAMPLES_PER_LOOP <= speechLen && codec2_fifo_free(verifyIn_) >= USER_SAMPLES_PER_LOOP)
        {
            codec2_fifo_write(verifyIn_, (short*)&speech[verifySpeechPos_], USER_SAMPLES_PER_LOOP);
            verifySpeechPos_ += USER_SAMPLES_PER_LOOP;
        }
        if (verifySpeechPos_ + USER_SAMPLES_PER_LOOP > speechLen)
        {
            radeTx_->finish();
        }
#if CONFIG_EZDV_RADE_VERIFY_LOOPBACK
        radeTx_->process(verifyIn_, verifyOut_);
        int n = codec2_fifo_used(verifyOut_);
        if (n > 0 && verifyModemLen_ + n <= VERIFY_MODEM_SAMPLES(speechLen))
        {
            codec2_fifo_read(verifyOut_, &verifyModem_[verifyModemLen_], n);
            verifyModemLen_ += n;
        }
#else
        // Out of the radio jack. The radio isn't keyed: nothing is told
        // about this transmission.
        radeTx_->process(verifyIn_, getAudioOutput(audio::AudioInput::ChannelLabel::RADIO_CHANNEL));
#endif // CONFIG_EZDV_RADE_VERIFY_LOOPBACK

        if (radeTx_->done())
        {
            ESP_LOGI(CURRENT_LOG_TAG, "verify: transmitted in %.1f s", (now - verifyStart_) / 1e6);
            delete radeTx_;
            radeTx_ = nullptr;
            codec2_fifo_destroy(verifyIn_);
            verifyIn_ = nullptr;
#if CONFIG_EZDV_RADE_VERIFY_LOOPBACK
            codec2_fifo_destroy(verifyOut_);
            verifyIn_ = codec2_fifo_create(VERIFY_FIFO_SAMPLES);
            assert(verifyIn_ != nullptr);
            ESP_LOGI(CURRENT_LOG_TAG, "verify: receiving %.1f s of modem signal from memory", verifyModemLen_ / (float)RADIO_SAMPLE_RATE);
            radeRx_ = new RadeReceiver();
            assert(radeRx_ != nullptr);
            RadeVerify::Start(RadeVerify::RX);
            verifyStart_ = esp_timer_get_time();
            verify_ = VERIFY_RECEIVING;
#else
            RadeVerify::Dump(RadeVerify::TX);
            printf("VERIFY DONE\n");
            verify_ = VERIFY_DONE;
#endif // CONFIG_EZDV_RADE_VERIFY_LOOPBACK
        }
        driver::PrintRadioLevels();
        return true;
    }

    if (verify_ == VERIFY_RECEIVING)
    {
        struct FIFO* speechOut = getAudioOutput(audio::AudioInput::ChannelLabel::USER_CHANNEL);
#if CONFIG_EZDV_RADE_VERIFY_LOOPBACK
        // The modem signal at real time, then some silence.
        size_t due = (now - verifyStart_) * RADIO_SAMPLE_RATE / 1000000;
        short chunk[RADIO_SAMPLES_PER_LOOP];
        while (verifyModemPos_ + RADIO_SAMPLES_PER_LOOP <= due && codec2_fifo_free(verifyIn_) >= RADIO_SAMPLES_PER_LOOP)
        {
            for (int i = 0; i < RADIO_SAMPLES_PER_LOOP; i++, verifyModemPos_++)
            {
                chunk[i] = verifyModemPos_ < verifyModemLen_ ? verifyModem_[verifyModemPos_] : 0;
            }
            codec2_fifo_write(verifyIn_, chunk, RADIO_SAMPLES_PER_LOOP);
        }
        radeRx_->process(verifyIn_, speechOut);
        bool finished = verifyModemPos_ >= verifyModemLen_ + VERIFY_SILENCE_AFTER_SAMPLES;
#else
        radeRx_->process(getAudioInput(audio::AudioInput::ChannelLabel::RADIO_CHANNEL), speechOut);
        if (radeRx_->isSynced())
        {
            if (!verifyHeardSignal_)
            {
                ESP_LOGI(CURRENT_LOG_TAG, "verify: in sync after %.1f s", (now - verifyStart_) / 1e6);
            }
            verifyHeardSignal_ = true;
            verifyLastSync_ = now;
        }
        bool finished = (verifyHeardSignal_ && now - verifyLastSync_ > VERIFY_SYNC_LOST_US) || now - verifyStart_ > VERIFY_RX_TIMEOUT_US
            || RadeVerify::NumFrames(RadeVerify::RX) >= 6000;
#endif // CONFIG_EZDV_RADE_VERIFY_LOOPBACK

        if (finished)
        {
            delete radeRx_;
            radeRx_ = nullptr;
#if CONFIG_EZDV_RADE_VERIFY_LOOPBACK
            RadeVerify::Dump(RadeVerify::TX);
#endif // CONFIG_EZDV_RADE_VERIFY_LOOPBACK
            RadeVerify::Dump(RadeVerify::RX);
            driver::DumpRadioPcm();
            RadeVerify::DumpModem();
            printf("VERIFY DONE\n");
            verify_ = VERIFY_DONE;
        }
    }

    driver::PrintRadioLevels();

    // The sync LED, as onTaskTick_ would set it (and sync changes in the log).
    static bool lastSynced = false;
    bool synced = verify_ == VERIFY_RECEIVING && radeRx_ != nullptr && radeRx_->isSynced();
    if (synced != lastSynced)
    {
        ESP_LOGI(CURRENT_LOG_TAG, "verify: %s at %.1f s", synced ? "in sync" : "out of sync", (now - verifyStart_) / 1e6);
        lastSynced = synced;
    }
    FreeDVSyncStateMessage message(synced);
    publish(&message);
    return true;
}
#endif // CONFIG_EZDV_RADE_VERIFY

void FreeDVTask::onTaskTick_()
{
    if (!isActive_) return;

#if CONFIG_EZDV_RADE_VERIFY
    if (verifyTick_()) return;
#endif // CONFIG_EZDV_RADE_VERIFY

#if CONFIG_EZDV_RADE_TX_SELF_TEST
    if (selfTestTick_()) return;
#endif // CONFIG_EZDV_RADE_TX_SELF_TEST

    bool syncLed = false;

    struct FIFO* codecInputFifo = nullptr;
    struct FIFO* codecOutputFifo = nullptr;
    if (isTransmitting_)
    {
        // Input is microphone, output is radio
        codecInputFifo = getAudioInput(audio::AudioInput::ChannelLabel::USER_CHANNEL);
        codecOutputFifo = getAudioOutput(audio::AudioInput::ChannelLabel::RADIO_CHANNEL);
    }
    else
    {
        // Input is radio, output is microphone
        codecInputFifo = getAudioInput(audio::AudioInput::ChannelLabel::RADIO_CHANNEL);
        codecOutputFifo = getAudioOutput(audio::AudioInput::ChannelLabel::USER_CHANNEL);
    }

    if (radeTx_ != nullptr)
    {
        radeTx_->process(codecInputFifo, codecOutputFifo);
        if (radeTx_->done())
        {
            // The end-of-over is out: back to receiving. Only one of the
            // two at a time, as both want the spare internal RAM.
            delete radeTx_;
            radeTx_ = nullptr;
            radeRx_ = new RadeReceiver();
            assert(radeRx_ != nullptr);

            TransmitCompleteMessage message;
            publish(&message);

            isEndingTransmit_ = false;
            isTransmitting_ = false;
        }
    }
    else if (radeRx_ != nullptr)
    {
        radeRx_->process(codecInputFifo, codecOutputFifo);
        syncLed = radeRx_->isSynced();
    }
    else
    {
        // Analog mode, just pipe through the audio (resampled: the radio's
        // is 8 kHz and the user's 16 kHz).
        Resampler& resampler = isTransmitting_ ? analogDown_ : analogUp_;
        int numIn = isTransmitting_ ? USER_SAMPLES_PER_LOOP : RADIO_SAMPLES_PER_LOOP;
        short inputBuf[USER_SAMPLES_PER_LOOP];
        short outputBuf[USER_SAMPLES_PER_LOOP];

        while (!(isTransmitting_ && isEndingTransmit_) && 
               codec2_fifo_free(codecOutputFifo) >= USER_SAMPLES_PER_LOOP &&
               codec2_fifo_read(codecInputFifo, inputBuf, numIn) == 0)
        {
            int numOut = resampler.process(inputBuf, numIn, outputBuf);
            codec2_fifo_write(codecOutputFifo, outputBuf, numOut);
        }

        if (isTransmitting_ && isEndingTransmit_)
        {
            // We've finished processing everything that's left, end TX now.
            TransmitCompleteMessage message;
            publish(&message);

            isEndingTransmit_ = false;
            isTransmitting_ = false;
        }
    }

    // Broadcast current sync state
    FreeDVSyncStateMessage* message = new FreeDVSyncStateMessage(syncLed);
    publish(message);
    delete message;
}

void FreeDVTask::onSetFreeDVMode_(DVTask* origin, SetFreeDVModeMessage* message)
{
    ESP_LOGI(CURRENT_LOG_TAG, "Setting FreeDV mode to %d", (int)message->mode);
    currentMode_ = (int)message->mode;
#if CONFIG_EZDV_RADE_VERIFY
    // The verification test runs RADE V2 itself.
    return;
#endif // CONFIG_EZDV_RADE_VERIFY

    stopRade_();
    if (message->mode == FreeDVMode::RADE_V2)
    {
        startRade_();
    }
}

void FreeDVTask::onSetPTTState_(DVTask* origin, FreeDVSetPTTStateMessage* message)
{
    ESP_LOGI(CURRENT_LOG_TAG, "Setting FreeDV transmit state to %d", (int)message->pttState);
#if CONFIG_EZDV_RADE_VERIFY
    // Not during the verification test.
    if (!message->pttState)
    {
        TransmitCompleteMessage complete;
        publish(&complete);
    }
    return;
#endif // CONFIG_EZDV_RADE_VERIFY

    if (isTransmitting_ && !message->pttState)
    {
        // Delay ending TX until we've processed what's remaining: for RADE
        // V2, until the end-of-over has gone out.
        isEndingTransmit_ = true;
        if (radeTx_ != nullptr)
        {
            radeTx_->finish();
        }
    }
    else if (!isTransmitting_ && message->pttState)
    {
        isEndingTransmit_ = false;
        isTransmitting_ = true;
        if (radeRx_ != nullptr)
        {
            delete radeRx_;
            radeRx_ = nullptr;
            radeTx_ = new RadeTransmitter();
            assert(radeTx_ != nullptr);
        }

        // Nothing reads the mic while receiving, so it holds up to a FIFO's
        // worth of audio from before PTT: drop it rather than send it late.
        struct FIFO* micFifo = getAudioInput(audio::AudioInput::ChannelLabel::USER_CHANNEL);
        short discard[USER_SAMPLES_PER_LOOP];
        while (micFifo != nullptr && codec2_fifo_read(micFifo, discard, USER_SAMPLES_PER_LOOP) == 0)
        {
            // empty
        }
    }
    else if (!message->pttState)
    {
        TransmitCompleteMessage message;
        publish(&message);
    }
}

void FreeDVTask::onRequestGetFreeDVMode_(DVTask* origin, RequestGetFreeDVModeMessage* message)
{
    SetFreeDVModeMessage msg((FreeDVMode)currentMode_);
    origin->post(&msg);
}

}

}

// Implement required Codec2 math methods below as CMSIS doesn't work on ESP32.
extern "C"
{
    void codec2_dot_product_f32(float* left, float* right, size_t len, float* result)
    {
        dsps_dotprod_f32(left, right, result, len);
    }

    void codec2_complex_dot_product_f32(COMP* left, COMP* right, size_t len, float* resultReal, float* resultImag)
    {
        float realTimesRealResult = 0; // ac
        float realTimesImag1Result = 0; // bc
        float realTimesImag2Result = 0; // ad
        float imagTimesImagResult = 0; // bi * di
        
        dsps_dotprode_f32((float*)left, (float*)right, &realTimesRealResult, len, 2, 2);
        dsps_dotprode_f32((float*)left + 1, (float*)right, &realTimesImag1Result, len, 2, 2);
        dsps_dotprode_f32((float*)left, (float*)right + 1, &realTimesImag2Result, len, 2, 2);
        dsps_dotprode_f32((float*)left + 1, (float*)right + 1, &imagTimesImagResult, len, 2, 2);
        
        *resultReal = realTimesRealResult - imagTimesImagResult;
        *resultImag = realTimesImag1Result + realTimesImag2Result;
    }

    /* Required memory allocation wrapper for embedded platforms. For ezDV, we want to allocate as much as possible
    on external RAM. */

    void* codec2_malloc(size_t size)
    {
        return heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_32BIT);
    }

    void* codec2_calloc(size_t nmemb, size_t size)
    {
        return heap_caps_calloc(nmemb, size, MALLOC_CAP_SPIRAM | MALLOC_CAP_32BIT);
    }

    void codec2_free(void* ptr)
    {
        heap_caps_free(ptr);
    }
}
