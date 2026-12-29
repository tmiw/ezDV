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

#include <algorithm>
#include <cmath>
#include <cstring>

#include "esp_log.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "driver/gpio.h"
#include "driver/i2s_std.h"

#include "TLV320.h"
#include "TLV320Message.h"

// TLV320 reset pin GPIO
#define TLV320_RESET_GPIO GPIO_NUM_13

// TLV320 I2S interface GPIOs
#define TLV320_MCLK_GPIO GPIO_NUM_3
#define TLV320_BCLK_GPIO GPIO_NUM_46
#define TLV320_WCLK_GPIO GPIO_NUM_9
#define TLV320_DIN_GPIO GPIO_NUM_11
#define TLV320_DOUT_GPIO GPIO_NUM_10

// TLV320 I2C address
#define TLV320_I2C_ADDRESS (0x18)

// Tag to prepend to log entries coming from this file.
#define CURRENT_LOG_TAG ("TLV320Driver")

// The codec's sample rate: the headset (user) channel's. The radio channel
// is resampled to and from RADIO_SAMPLE_RATE (see AudioInput.h).
#define SAMPLE_RATE USER_SAMPLE_RATE
#define RADIO_RESAMPLER_CUTOFF_HZ (3700)
#define RADIO_RESAMPLER_TAPS (64)



#if CONFIG_EZDV_RADE_VERIFY
namespace
{
// Radio channel levels for the verification build, logged every second.
struct LevelStats
{
    double sumSq = 0;
    int peak = 0, clipped = 0, n = 0;
    void add(const short* x, int count, int stride)
    {
        for (int i = 0; i < count; i++)
        {
            int v = x[i * stride];
            int a = v < 0 ? -v : v;
            sumSq += (double)v * v;
            if (a > peak) peak = a;
            if (a >= 32000) clipped++;
        }
        n += count;
    }
    float rmsDb() const { return n ? 10 * log10f((float)(sumSq / n) / (32768.0f * 32768.0f) + 1e-12f) : -120; }
    float peakDb() const { return 20 * log10f(peak / 32768.0f + 1e-6f); }
};
LevelStats AdcStats_, DacStats_;
int64_t LevelStart_ = 0;

// Audio stream glitches: radio output intervals padded with silence (and
// samples padded), radio input samples that didn't fit in the FIFO, and I2S
// DMA underruns/overruns.
int DacPadded_ = 0, DacPaddedSamples_ = 0, AdcDropped_ = 0;
volatile int I2sTxUnderruns_ = 0, I2sRxOverruns_ = 0;
// Timing of the audio task's loop: the longest gap between I2S reads, and the
// longest I2S read and write calls (us).
int64_t LastReadEnd_ = 0;
int WorstReadGap_ = 0, WorstRead_ = 0, WorstWrite_ = 0;

bool IRAM_ATTR OnI2sSendOverflow_(i2s_chan_handle_t, i2s_event_data_t*, void*)
{
    I2sTxUnderruns_ = I2sTxUnderruns_ + 1;
    return false;
}

bool IRAM_ATTR OnI2sRecvOverflow_(i2s_chan_handle_t, i2s_event_data_t*, void*)
{
    I2sRxOverruns_ = I2sRxOverruns_ + 1;
    return false;
}

// Raw radio input (16 kHz) while the line is idle and while a signal is
// expected, for looking at the noise.
#define PCM_SECONDS (4)
#define PCM_SAMPLES (PCM_SECONDS * SAMPLE_RATE)
const int64_t PcmStartUs_[2] = { 20000000, 45000000 };
const char* PcmNames_[2] = { "IDLE", "SIGNAL" };
short* Pcm_[2] = { nullptr, nullptr };
int PcmLen_[2] = { 0, 0 };
}
#endif

namespace ezdv
{

namespace driver
{

using namespace std::placeholders;

TLV320::TLV320(I2CMaster* i2cMaster)
    : DVTask("TLV320Driver", 17 /* above the DSP (FreeDVTask, FlexVitaTask): the I2S DMA only buffers 75 ms */, 4096, tskNO_AFFINITY, 10, pdMS_TO_TICKS(10))
    , audio::AudioInput(2, 2)
    , currentPage_(-1) // This will cause the page to be set to 0 on first I2C write.
    , i2sTxDevice_(nullptr)
    , i2sRxDevice_(nullptr)
    , int1Gpio_(this, std::bind(&TLV320::onInterrupt1Fire_, this, _2), false, true, false)
    , int2Gpio_(this, std::bind(&TLV320::onInterrupt2Fire_, this, _2), false, true, false)
    , radioIn_(SAMPLE_RATE, RADIO_SAMPLE_RATE, RADIO_RESAMPLER_CUTOFF_HZ, RADIO_RESAMPLER_TAPS)
    , radioOut_(RADIO_SAMPLE_RATE, SAMPLE_RATE, RADIO_RESAMPLER_CUTOFF_HZ, RADIO_RESAMPLER_TAPS)
{
    // Register message handlers
    registerMessageHandler<storage::LeftChannelVolumeMessage>(this, &TLV320::onLeftChannelVolume_);
    registerMessageHandler<storage::RightChannelVolumeMessage>(this, &TLV320::onRightChannelVolume_);

    initializeResetGPIO_();
    
    i2cDevice_ = i2cMaster->getDevice(TLV320_I2C_ADDRESS);
    assert(i2cDevice_ != nullptr);
}

TLV320::~TLV320()
{
    delete i2cDevice_;
}

void TLV320::onTaskStart_()
{
    // To begin, we need to hard reset the TLV320.
    ESP_LOGI(CURRENT_LOG_TAG, "reset TLV320");
    initializeResetGPIO_();
    tlv320HardReset_();
    
    // Make sure the TLV320 is actually there. If not, no point in continuing.
    bool result = false;
    getConfigurationOption_(0, 0, &result);
    if (!result)
    {
        ESP_LOGW(CURRENT_LOG_TAG, "Cannot communicate with TLV320, possibly using ezDV on board without one");
        return;
    }
    
    // Initialize I2S.
    initializeI2S_();
    
    // Enable required clocks.
    ESP_LOGI(CURRENT_LOG_TAG, "configure clocks");
    tlv320ConfigureClocks_();
    
    // Configure processing blocks
    ESP_LOGI(CURRENT_LOG_TAG, "configure processing blocks");
    tlv320ConfigureProcessingBlocks_();
    
    ESP_LOGI(CURRENT_LOG_TAG, "configure LDOs");
    tlv320ConfigurePower_();
    
    // Set power and I/O routing (ADC).
    ESP_LOGI(CURRENT_LOG_TAG, "configure routing for ADC");
    tlv320ConfigureRoutingADC_();
    
    // Set power and I/O routing (DAC).
    ESP_LOGI(CURRENT_LOG_TAG, "configure routing for DAC");
    tlv320ConfigureRoutingDAC_();

    // Enable interrupts
    ESP_LOGI(CURRENT_LOG_TAG, "configuring interrupts");
    tlv320ConfigureInterrupts_();

    // Note: restoring AGC volumes is delayed until we get the power-on
    // volumes from storage.
    ESP_LOGI(CURRENT_LOG_TAG, "all audio codec config complete");
}

void TLV320::onTaskSleep_()
{
    // Stop reading from I2S.
    if (i2sRxDevice_ != nullptr)
    {
        i2s_channel_disable(i2sRxDevice_);
        i2s_del_channel(i2sRxDevice_);
    }
    
    if (i2sTxDevice_ != nullptr)
    {
        i2s_channel_disable(i2sTxDevice_);
        i2s_del_channel(i2sTxDevice_);
    }
    
    i2sRxDevice_ = nullptr;
    i2sTxDevice_ = nullptr;

    tlv320HardReset_();
}

void TLV320::onTaskTick_()
{
    if (i2sRxDevice_ == nullptr || i2sTxDevice_ == nullptr) return;
#if CONFIG_EZDV_RADE_VERIFY
    logRadioLevels_();
#endif

    short* tempData = tempData_;
    memset(tempData_, 0, sizeof(tempData_));
    
    // Perform read from I2S. 
    size_t bytesRead = sizeof(tempData_);
#if CONFIG_EZDV_RADE_VERIFY
    int64_t readStart = esp_timer_get_time();
    if (LastReadEnd_ != 0) WorstReadGap_ = std::max(WorstReadGap_, (int)(readStart - LastReadEnd_));
#endif
    ESP_ERROR_CHECK(i2s_channel_read(i2sRxDevice_, tempData, sizeof(tempData_), &bytesRead, portMAX_DELAY));
#if CONFIG_EZDV_RADE_VERIFY
    LastReadEnd_ = esp_timer_get_time();
    WorstRead_ = std::max(WorstRead_, (int)(LastReadEnd_ - readStart));
#endif

    // Output channel bytes to configured output FIFOs: the user's as is,
    // the radio's at 8 kHz.
    struct FIFO* leftChannelFifo = getAudioOutput(audio::AudioInput::ChannelLabel::LEFT_CHANNEL);
    struct FIFO* rightChannelFifo = getAudioOutput(audio::AudioInput::ChannelLabel::RIGHT_CHANNEL);
    int numRead = bytesRead / 2 / sizeof(short);
    short* channelData = channelData_;
    short* radioData = radioData_;
    for (int index = 0; index < numRead; index++)
    {
        channelData[index] = tempData[2*index];
    }
    if (leftChannelFifo != nullptr) codec2_fifo_write(leftChannelFifo, channelData, numRead);
    for (int index = 0; index < numRead; index++)
    {
        channelData[index] = tempData[2*index + 1];
    }
#if CONFIG_EZDV_RADE_VERIFY
    AdcStats_.add(channelData, numRead, 1);
    for (int w = 0; w < 2; w++)
    {
        int64_t now = esp_timer_get_time();
        if (now < PcmStartUs_[w] || PcmLen_[w] >= PCM_SAMPLES) continue;
        if (Pcm_[w] == nullptr)
        {
            Pcm_[w] = (short*)heap_caps_malloc(PCM_SAMPLES * sizeof(short), MALLOC_CAP_SPIRAM);
            if (Pcm_[w] == nullptr) { PcmLen_[w] = PCM_SAMPLES; continue; }
        }
        int n = std::min(numRead, PCM_SAMPLES - PcmLen_[w]);
        memcpy(&Pcm_[w][PcmLen_[w]], channelData, n * sizeof(short));
        PcmLen_[w] += n;
    }
#endif
    // No resampling when the radio's audio goes elsewhere (e.g. an IC-705).
    int numRadio = rightChannelFifo != nullptr ? radioIn_.process(channelData, numRead, radioData) : 0;
#if CONFIG_EZDV_RADE_VERIFY
    if (rightChannelFifo != nullptr && codec2_fifo_write(rightChannelFifo, radioData, numRadio) != 0) AdcDropped_ += numRadio;
#else
    if (rightChannelFifo != nullptr) codec2_fifo_write(rightChannelFifo, radioData, numRadio);
#endif

    leftChannelFifo = getAudioInput(audio::AudioInput::ChannelLabel::LEFT_CHANNEL);
    rightChannelFifo = getAudioInput(audio::AudioInput::ChannelLabel::RIGHT_CHANNEL);
    if ((leftChannelFifo && codec2_fifo_used(leftChannelFifo) >= I2S_NUM_SAMPLES_PER_INTERVAL) || 
        (rightChannelFifo && codec2_fifo_used(rightChannelFifo) >= RADIO_SAMPLES_PER_INTERVAL))
    {
        memset(tempData_, 0, sizeof(tempData_));
        
        // Whatever there is of each, padded with silence.
        memset(channelData_, 0, sizeof(channelData_));
        if (leftChannelFifo)
        {
            int n = std::min(codec2_fifo_used(leftChannelFifo), (int)I2S_NUM_SAMPLES_PER_INTERVAL);
            codec2_fifo_read(leftChannelFifo, channelData, n);
        }
        for (auto index = 0; index < I2S_NUM_SAMPLES_PER_INTERVAL; index++)
        {
            tempData[2*index] = channelData[index];
        }

        memset(radioData_, 0, sizeof(radioData_));
        bool radioOut = rightChannelFifo && codec2_fifo_used(rightChannelFifo) > 0;
        if (radioOut)
        {
            int n = std::min(codec2_fifo_used(rightChannelFifo), (int)RADIO_SAMPLES_PER_INTERVAL);
            codec2_fifo_read(rightChannelFifo, radioData, n);
#if CONFIG_EZDV_RADE_VERIFY
            if (n < RADIO_SAMPLES_PER_INTERVAL) { DacPadded_++; DacPaddedSamples_ += RADIO_SAMPLES_PER_INTERVAL - n; }
#endif
        }
        if (radioOut) // silence needs no resampling (tempData is already zero)
        {
            radioOut_.process(radioData, RADIO_SAMPLES_PER_INTERVAL, channelData);
            for (auto index = 0; index < I2S_NUM_SAMPLES_PER_INTERVAL; index++)
            {
                tempData[2*index + 1] = channelData[index];
            }
        }
        
#if CONFIG_EZDV_RADE_VERIFY
        DacStats_.add(&tempData[1], I2S_NUM_SAMPLES_PER_INTERVAL, 2);
#endif
        size_t bytesWritten = 0;
#if CONFIG_EZDV_RADE_VERIFY
        int64_t writeStart = esp_timer_get_time();
#endif
        ESP_ERROR_CHECK(i2s_channel_write(i2sTxDevice_, tempData, sizeof(tempData_), &bytesWritten, portMAX_DELAY));
#if CONFIG_EZDV_RADE_VERIFY
        WorstWrite_ = std::max(WorstWrite_, (int)(esp_timer_get_time() - writeStart));
#endif
    }
}

#if CONFIG_EZDV_RADE_VERIFY
// Saves the last second's radio levels and glitch counts, for
// PrintRadioLevels() to print from another task: anything that can block (the
// console, I2C) stays out of the audio task.
namespace
{
portMUX_TYPE LevelsLock_ = portMUX_INITIALIZER_UNLOCKED;
struct LevelsSnapshot
{
    float adcRms, adcPeak, dacRms, dacPeak;
    int adcClipped, dacClipped, dacPadded, dacPaddedSamples, adcDropped, i2sUnderruns, i2sOverruns;
    int worstReadGap, worstRead, worstWrite;
    bool fresh;
} Levels_ = {};
}

void TLV320::logRadioLevels_()
{
    int64_t now = esp_timer_get_time();
    if (LevelStart_ == 0) LevelStart_ = now;
    if (now - LevelStart_ < 1000000) return;
    LevelStart_ = now;

    LevelsSnapshot l = { AdcStats_.rmsDb(), AdcStats_.peakDb(), DacStats_.rmsDb(), DacStats_.peakDb(),
        AdcStats_.clipped, DacStats_.clipped, DacPadded_, DacPaddedSamples_, AdcDropped_,
        (int)I2sTxUnderruns_, (int)I2sRxOverruns_, WorstReadGap_, WorstRead_, WorstWrite_, true };
    WorstReadGap_ = WorstRead_ = WorstWrite_ = 0;
    portENTER_CRITICAL(&LevelsLock_);
    Levels_ = l;
    portEXIT_CRITICAL(&LevelsLock_);

    AdcStats_ = LevelStats();
    DacStats_ = LevelStats();
    DacPadded_ = DacPaddedSamples_ = AdcDropped_ = 0;
    I2sTxUnderruns_ = 0;
    I2sRxOverruns_ = 0;
}

void PrintRadioLevels()
{
    portENTER_CRITICAL(&LevelsLock_);
    LevelsSnapshot l = Levels_;
    Levels_.fresh = false;
    portEXIT_CRITICAL(&LevelsLock_);
    if (!l.fresh) return;
    ESP_LOGI("TLV320Driver", "levels: radio ADC rms %.1f dBFS peak %.1f dBFS clipped %d; radio DAC rms %.1f dBFS peak %.1f dBFS clipped %d; "
        "glitches: DAC padded %d (%d samples), ADC dropped %d, I2S underruns %d overruns %d; worst read gap %.1f ms, read %.1f ms, write %.1f ms",
        l.adcRms, l.adcPeak, l.adcClipped, l.dacRms, l.dacPeak, l.dacClipped,
        l.dacPadded, l.dacPaddedSamples, l.adcDropped, l.i2sUnderruns, l.i2sOverruns,
        l.worstReadGap / 1000.0f, l.worstRead / 1000.0f, l.worstWrite / 1000.0f);
}
#endif

#if CONFIG_EZDV_RADE_VERIFY
void DumpRadioPcm()
{
    static const char tab[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    for (int w = 0; w < 2; w++)
    {
        if (Pcm_[w] == nullptr) continue;
        const uint8_t* d = (const uint8_t*)Pcm_[w];
        size_t len = PcmLen_[w] * sizeof(short);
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
            printf("PCM %s %s\n", PcmNames_[w], line);
            if ((off / 192) % 64 == 63) vTaskDelay(1);
        }
        printf("PCM %s END %d\n", PcmNames_[w], PcmLen_[w]);
    }
    fflush(stdout);
}
#endif

void TLV320::setVolumeCommon_(uint8_t reg, int8_t vol)
{
    ESP_LOGI(CURRENT_LOG_TAG, "Volume control: setting volume on register %d to %d", (int)reg, vol);    
    setConfigurationOption_(0, reg, vol);
}

void TLV320::onLeftChannelVolume_(DVTask* origin, storage::LeftChannelVolumeMessage* message)
{
    setVolumeCommon_(65, message->volume);
}

void TLV320::onRightChannelVolume_(DVTask* origin, storage::RightChannelVolumeMessage* message)
{
#if defined(CONFIG_EZDV_RADE_VERIFY_RADIO_DAC_VOLUME) && CONFIG_EZDV_RADE_VERIFY_RADIO_DAC_VOLUME != 1000
    ESP_LOGI(CURRENT_LOG_TAG, "verify: radio output volume %d instead of the saved %d", CONFIG_EZDV_RADE_VERIFY_RADIO_DAC_VOLUME, message->volume);
    setVolumeCommon_(66, CONFIG_EZDV_RADE_VERIFY_RADIO_DAC_VOLUME);
#else
    setVolumeCommon_(66, message->volume);
#endif
}

void TLV320::setPage_(uint8_t page)
{
    uint8_t buf[] = { page };
    i2cDevice_->writeBytes(0, buf, sizeof(buf));
    currentPage_ = page;
}

void TLV320::setConfigurationOption_(uint8_t page, uint8_t reg, uint8_t val)
{
    if (page != currentPage_)
    {
        setPage_(page);
    }
    
    uint8_t buf[] = { val };
    i2cDevice_->writeBytes(reg, buf, sizeof(buf));
}

void TLV320::setConfigurationOptionMultiple_(uint8_t page, uint8_t reg, uint8_t* val, uint8_t size)
{
    if (page != currentPage_)
    {
        setPage_(page);
    }

    i2cDevice_->writeBytes(reg, val, size);
}

uint8_t TLV320::getConfigurationOption_(uint8_t page, uint8_t reg, bool* readResult)
{
    if (page != currentPage_)
    {
        setPage_(page);
    }
    
    uint8_t result[] = { 0 };
    auto rv = i2cDevice_->readBytes(reg, result, sizeof(result));
    if (!rv)
    {
        ESP_LOGE(CURRENT_LOG_TAG, "Could not read bytes from I2C!");
    }
    
    if (readResult != nullptr)
    {
        *readResult = rv;
    }
    
    return result[0];
}

void TLV320::initializeI2S_()
{
    // Get the default channel configuration by helper macro.
    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);

    // Update DMA info for the channel to prevent overflows.
    //chan_cfg.dma_desc_num = 16;
    //chan_cfg.dma_frame_num = I2S_NUM_SAMPLES_PER_INTERVAL;
    chan_cfg.auto_clear = true;
    
    // Allocate a new full duplex channel and get the handles of the channels
    ESP_ERROR_CHECK(i2s_new_channel(&chan_cfg, &i2sTxDevice_, &i2sRxDevice_));
#if CONFIG_EZDV_RADE_VERIFY
    i2s_event_callbacks_t txCallbacks = {};
    txCallbacks.on_send_q_ovf = OnI2sSendOverflow_;
    ESP_ERROR_CHECK(i2s_channel_register_event_callback(i2sTxDevice_, &txCallbacks, nullptr));
    i2s_event_callbacks_t rxCallbacks = {};
    rxCallbacks.on_recv_q_ovf = OnI2sRecvOverflow_;
    ESP_ERROR_CHECK(i2s_channel_register_event_callback(i2sRxDevice_, &rxCallbacks, nullptr));
#endif

    // Set up configuration for the I2S device:
    //     16 KHz sample rate
    //     Philips format (1 bit shifted, 16 bit/channel stereo)
    //     GPIOs as listed
    i2s_std_config_t i2sConfiguration = {
        .clk_cfg = {
            .sample_rate_hz = SAMPLE_RATE,
            .clk_src = I2S_CLK_SRC_DEFAULT,
            .ext_clk_freq_hz = 0, // ignored by ESP-IDF
            .mclk_multiple = I2S_MCLK_MULTIPLE_256, // MCLK = 4.096 MHz, for the codec's PLL
        },
        .slot_cfg = I2S_STD_PHILIP_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {
            .mclk = TLV320_MCLK_GPIO,
            .bclk = TLV320_BCLK_GPIO,
            .ws = TLV320_WCLK_GPIO,
            .dout = TLV320_DOUT_GPIO,
            .din = TLV320_DIN_GPIO,
            .invert_flags = {
                .mclk_inv = false,
                .bclk_inv = false,
                .ws_inv = false,
            },
        },
    };

    ESP_ERROR_CHECK(i2s_channel_init_std_mode(i2sTxDevice_, &i2sConfiguration));
    ESP_ERROR_CHECK(i2s_channel_init_std_mode(i2sRxDevice_, &i2sConfiguration));
    ESP_ERROR_CHECK(i2s_channel_enable(i2sTxDevice_));
    ESP_ERROR_CHECK(i2s_channel_enable(i2sRxDevice_));
}

void TLV320::initializeResetGPIO_()
{
    gpio_intr_disable(TLV320_RESET_GPIO);
    gpio_set_direction(TLV320_RESET_GPIO, GPIO_MODE_OUTPUT);
    gpio_set_pull_mode(TLV320_RESET_GPIO, GPIO_FLOATING);
    gpio_set_level(TLV320_RESET_GPIO, 1); // active low
}

void TLV320::tlv320HardReset_()
{
    // TLV320's reset line must be held low for 10ns for the reset
    // to start. We also have to wait for 1ms after the reset
    // goes high for everything to reset properly. See section 3.1-3.2 
    // of the Application Reference Guide 
    // (https://www.ti.com/lit/an/slaa408a/slaa408a.pdf).
    gpio_set_level(TLV320_RESET_GPIO, 0);
    esp_rom_delay_us(1);
    gpio_set_level(TLV320_RESET_GPIO, 1);
    vTaskDelay(pdMS_TO_TICKS(1));
}

void TLV320::tlv320ConfigureClocks_()
{
    // Clock calculations for 16K sample rate per guide at 
    // https://www.ti.com/lit/an/slaa404c/slaa404c.pdf
            
    // AOSR = 128
    // DOSR = 384
    // ADC_FS = 16K
    // DAC_FS = 16K
    // ADC_MOD_CLK = AOSR * ADC_FS = 128 * 16000 = 2.048 MHz <= 6.758 MHz
    // DAC_MOD_CLK = DOSR * DAC_FS = 384 * 16000 = 6.144 MHz <= 6.758 MHz
    
    // ADC Processing Block = PRB_R1
    // DAC Processing Block = PRB_P1
    // MADC = 24
    // MDAC = 8
    // ADC_CLK = MADC * ADC_MOD_CLK = 24 * 2.048 MHz = 49.152 MHz
    // DAC_CLK = MDAC * DAC_MOD_CLK = 8 * 6.144 MHz = 49.152 MHz
    // (MADC * AOSR) / 32 = 3072 / 32 = 96 >= RC(R1) = 6
    // (MDAC * DOSR) / 32 = 3072 / 32 = 96 >= RC(P1) = 8
    // ADC_CLK <= 55.296 MHz
    // DAC_CLK <= 55.296 MHz
    
    // NADC = 2
    // NDAC = 2
    // CODEC_CLKIN = NADC * ADC_CLK = NDAC * DAC_CLK = 98.304 MHz
    // CODEC_CLKIN <= 137MHz
    // CODEC_CLKIN from PLL_CLK
    
    // PLL_CLK = MCLK * R * J.D/P
    // 98.304 MHz = 4.096 * 1 * 24.0000 / 1
    // P = 1, R = 1, J = 24, D = 0 

    uint8_t pllOpts[] = {
        // Set CODEC_CLKIN to PLL and use MCLK for PLL
        // (Page 0, register 4)
        (0 << 2) | 0b11,

        // Set PLL P = 1, R = 1, J = 24, D = 0, power up PLL
        // (Page 0, registers 5-8)
        (1 << 7) | (0b001 << 4) | (0b001),  // P, R, power up
        24, // J
        0, // D[MSB]
        0 // D[LSB]
    };
    setConfigurationOptionMultiple_(0, 4, pllOpts, 5);

    // Wait 10ms for PLL to become available
    // (Section 2.7.1, "TLV320AIC3254 Application Reference Guide")
    vTaskDelay(pdMS_TO_TICKS(10));
        
    // Set NDAC = 2, MDAC = 8. Power on divider.
    // (Page 0, registers 11 and 12)
    // Program DOSR to 384 (Page 0, registers 13-14)
    uint8_t dacOpts[] = {
        (1 << 7) | 2,
        (1 << 7) | 8,
        384 >> 8,
        384 & 0xFF
    };
    setConfigurationOptionMultiple_(0, 11, dacOpts, 4);
        
    // Set NADC = 2, MADC = 24. (Page 0, registers 18 and 19)
    // Program AOSR to 128 (Page 0, register 20).
    uint8_t adcOpts[] = {
        2,
        (1 << 7) | 24,
        128
    };
    setConfigurationOptionMultiple_(0, 18, adcOpts, 2);
    
    // Set I2S word size to 16 bits (Page 0, register 27)
    setConfigurationOption_(0, 27, 0);
    
#if 0
    // Loopback audio at the ADC/DAC level
    setConfigurationOption_(0, 29, 1 << 4);
#endif // 0
}

void TLV320::tlv320ConfigurePower_()
{
    // Power up AVDD LDO
    setConfigurationOption_(1, 2, (1 << 3) | (1 << 0));
    
    // Disable weak AVDD in presence of external AVDD supply (Page 1, register 1)
    setConfigurationOption_(1, 1, (1 << 3));
    
    // AVDD/DVDD 1.72V, AVDD LDO powered up (Page 1, register 2)
    setConfigurationOption_(1, 2, (0 << 3) | (1 << 0));
    
    // Set full chip common mode to 0.9V
    // HP output CM = 1.65V
    // HP driver supply = LDOin voltage
    // Line output CM = 1.65V
    // Line output supply = LDOin voltage
    // (Page 1, register 10)
    setConfigurationOption_(1, 10, (3 << 4) | (1 << 3) | (1 << 1) | (1 << 0));
    
    // Set ADC PTM to PTM_R1 (Page 1, register 61)
    setConfigurationOption_(1, 61, 0xFF);
    
    // Set DAC PTM to PTM_P1 (Page 1, registers 3-4)
    // Note: PTM_P4 requires >= 20 bits for I2S, hence not used here.
    uint8_t dacPtm[] = {
        0x2 << 2,
        0x2 << 2
    };
    setConfigurationOptionMultiple_(1, 3, dacPtm, 2);
    
    // Set input powerup time to 3.1ms (Page 1, register 71)
    setConfigurationOption_(1, 71, 0b110001);
    
    // REF will power up in 40ms (Page 1, register 123)
    setConfigurationOption_(1, 123, 1);
}

void TLV320::tlv320ConfigureProcessingBlocks_()
{
    // Set ADC_PRB and DAC_PRB to P1 and R1 (Page 0, registers 60-61).
    // Note: Use ADC_PRB = R2 if enabling the ADC filter below.
    uint8_t prb[] = {
        1,
        1
    };
    setConfigurationOptionMultiple_(0, 60, prb, 2);
    
    // Set ADC filter coefficients for HPF, center frequency 130 Hz
    // (Butterworth, at 16 kHz). All five biquads on both channels are set
    // to this filter to reduce background hiss in the recorded audio.
    uint8_t adcFilter[] = {
        0x7B, 0x76, 0x54, 0x00,
        0x84, 0x89, 0xAC, 0x00,
        0x7B, 0x76, 0x54, 0x00,
        0x7B, 0x61, 0x92, 0x00,
        0x88, 0xE9, 0xD2, 0x00
    };
    setConfigurationOptionMultiple_(8, 36, adcFilter, sizeof(adcFilter));
    setConfigurationOptionMultiple_(9, 44, adcFilter, sizeof(adcFilter));
    setConfigurationOptionMultiple_(8, 56, adcFilter, sizeof(adcFilter));
    setConfigurationOptionMultiple_(9, 64, adcFilter, sizeof(adcFilter));
    setConfigurationOptionMultiple_(8, 76, adcFilter, sizeof(adcFilter));
    setConfigurationOptionMultiple_(9, 84, adcFilter, sizeof(adcFilter));
    setConfigurationOptionMultiple_(8, 96, adcFilter, sizeof(adcFilter));
    setConfigurationOptionMultiple_(9, 104, adcFilter, sizeof(adcFilter));
    setConfigurationOptionMultiple_(8, 116, adcFilter, sizeof(adcFilter));
    setConfigurationOptionMultiple_(9, 124, adcFilter, sizeof(adcFilter));
}

void TLV320::tlv320ConfigureRoutingADC_()
{
    // Enable 2.5V mic bias on headset jack using LDOIN (Page 1, register 51)
    setConfigurationOption_(1, 51, (1 << 6) | (0b10 << 4) | (1 << 3));
    
    // Set ADC routing: IN1_L left channel, IN1_R right channel,
    // 20kohm impedence (Page 1, registers 52, 54, 55, 57)
    setConfigurationOption_(1, 52, 0b10 << 6);
    setConfigurationOption_(1, 54, 0b10 << 6);
    setConfigurationOption_(1, 55, 0b10 << 6);
    setConfigurationOption_(1, 57, 0b10 << 6);
    
    // Weakly connect all unused inputs to ground.
    // (Page 1, register 58)
    setConfigurationOption_(1, 58, (1 << 5) | (1 << 4) | (1 << 3) | (1 << 2));
    
    // Unmute PGAs, gain = 6dB due to 20k impedence
    // (Page 1, registers 59 and 60)
    setConfigurationOption_(1, 59, 0x0c);
    setConfigurationOption_(1, 60, 0x0c);
    
    // Power on ADC (Page 0, register 81)
    setConfigurationOption_(0, 81, (1 << 7) | (1 << 6));
    
    // Unmute ADC (Page 0, register 82)
    setConfigurationOption_(0, 82, 0);
    
    //setConfigurationOption_(0, 84, 0b0101000 /*0x0c*/);
    
    tlv320ConfigureAGC_();
}

void TLV320::tlv320ConfigureRoutingDAC_()
{
    // 6kohm depop, N = 6.0 (Page 1, register 20)
    setConfigurationOption_(1, 20, (0b1010 << 2) | (0b01 << 0));
    
    // Set DAC routing: HPL, HPR come from DAC
    // (Page 1, registers 12 and 13)
    setConfigurationOption_(1, 12, 1 << 3);
    setConfigurationOption_(1, 13, 1 << 3);
    
    // Unmute HPL and HPR, gain = 0dB
    // (Page 1, registers 16 and 17)
    setConfigurationOption_(1, 16, 0);
    setConfigurationOption_(1, 17, 0);

    // Power up HPL and HPR
    // (Page 1, register 9)
    setConfigurationOption_(1, 9, (1 << 5) | (1 << 4));
    
    // Wait until gain fully applied. This effectively takes ~2.5s
    // to complete unless the TLV320 gets back to us sooner.
    // (Page 1, register 63)
    uint8_t gainRegVal = 0;
    int count = 0;
    do
    {
        vTaskDelay(pdMS_TO_TICKS(10));
        gainRegVal = getConfigurationOption_(1, 63);
    } while ((count++ <= 250) && (gainRegVal & (0b11 << 6)) == 0);

    if (count > 250)
    {
        ESP_LOGW(CURRENT_LOG_TAG, "Timed out waiting for gain to fully apply, assuming it's already taken effect");
    }
    
    // Power on DAC (Page 0, register 63)
    setConfigurationOption_(0, 63, (1 << 7) | (1 << 6) | (1 << 4) | (1 << 2) | (1 << 1));
    
    // Unmute DAC (Page 0, register 64)
    setConfigurationOption_(0, 64, 0);
}

void TLV320::tlv320ConfigureAGC_()
{
    uint8_t agcConfig[] = {
        // Enable AGC, -16dB target, gain hysteresis disabled
        (1 << 7) | (0b101 << 4) | (0b00 << 0),  
        
        // Hysteresis 2dB, -90dB noise threshold
        (0b01 << 6) | (0b11111 << 1),
        
        // 40dB maximum gain
        0x50, //0b100100,
        
        // Attack and decay times and debounce are in samples: each scale
        // factor is one step (twice) more than at 8 kHz, for the same times.

        // Attack time = 20ms (25 * 32 clocks, scale 2)
        0x09,
        
        // Decay time = 500ms (19 * 512 clocks, scale 2)
        0x33,
        
        // Noise debounce = 0ms
        0x00,
        
        // Signal debounce = 2ms
        0x07,
    };
    
    // Set AGC configuration for both channels (page 0, register 86 for left, register 94 for right)
    setConfigurationOptionMultiple_(0, 86, agcConfig, sizeof(agcConfig));
    setConfigurationOptionMultiple_(0, 94, agcConfig, sizeof(agcConfig));
}

void TLV320::tlv320ConfigureInterrupts_()
{
    // Set headphone overcurrent detection debounce to 128ms
    // (Page 1, Register 11, Bit D4 = 1, D3-1 = 101)
    setConfigurationOption_(1, 11, (1 << 4) | (0b101 << 1));
    
    // Use INT1 for ADC/DAC overload event
    // (Page 0, Register 48, Bit D2 = 1)

    // Use INT2 for button press, headset detect event
    // (Page 0, Register 49, Bit D6 = 1)

    uint8_t interruptConfig[] = 
    {
        (1 << 2) | (1 << 0),
        (1 << 7) | (1 << 6) | (1 << 0)
    };
    setConfigurationOptionMultiple_(0, 48, interruptConfig, sizeof(interruptConfig));

    // Disable SCLK so we can use it for headset detection
    // (Page 0, Register 56, D2-D1 = 00)
    setConfigurationOption_(0, 56, 0b00 << 1);

    // Enable headset detection (required for button detection) with 32ms debounce.
    // (Page 0, Register 67, D7 = 1)
    setConfigurationOption_(0, 67, (1 << 7) | (0b11 << 0));

    // INT1 output on MFP4
    // (Page 0, Register 55, Bits D4-D1 = 0100)
    setConfigurationOption_(0, 55, 0b0100 << 1);

    // INT2 output on MFP5
    // (Page 0, Register 52, Bits D5-D2 = 0110)
    setConfigurationOption_(0, 52, 0b0110 << 2);

    // Enable interrupts
    int1Gpio_.start();
    int1Gpio_.enableInterrupt(true);
    int2Gpio_.start();
    int2Gpio_.enableInterrupt(true);
}

void TLV320::onInterrupt1Fire_(bool state)
{
    // Page 0, register 42, bits D3-D2 contain the ADC channels that
    // overloaded.
    auto val = getConfigurationOption_(0, 42);
    bool leftAdcOverload = val & (1 << 3);
    bool rightAdcOverload = val & (1 << 2);

    if (state && (leftAdcOverload || rightAdcOverload))
    {
        ESP_LOGW(CURRENT_LOG_TAG, "ADC overload! (Left/User = %d, Right/Radio = %d)", leftAdcOverload, rightAdcOverload);

        // Broadcast current ADC status to interested parties.
        OverloadStateMessage message(leftAdcOverload, rightAdcOverload);
        publish(&message);
    }
    else
    {
        // Broadcast "clear" ADC message so that any indication (LED, etc.)
        // doesn't remain.
        OverloadStateMessage message(false, false);
        publish(&message);
    }
}

void TLV320::onInterrupt2Fire_(bool state)
{   
    if (state)
    {
        // Page 0, register 44, bit D5 contains the status of the headset button
        auto val = getConfigurationOption_(0, 44);
        ESP_LOGI(CURRENT_LOG_TAG, "button state: %x", val);
        if (val & (1 << 5))
        {
            ESP_LOGI(CURRENT_LOG_TAG, "Headset button pressed");

            HeadsetButtonPressMessage message;
            publish(&message);
        }
    }
}

} // namespace driver

} // namespace ezdv