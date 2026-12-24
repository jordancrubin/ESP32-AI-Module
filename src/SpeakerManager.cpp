/*
  SpeakerManager.cpp - ESP32 AI Module Audio Output
  Manages I2S audio playback via MAX98357A or similar DACs.
  
  https://www.youtube.com/@rubin-tech
  2026 Jordan Rubin.
*/
#include "SpeakerManager.h"
#include <math.h>
#include <FS.h>
#include <LittleFS.h>
#include "MP3DecoderHelix.h"
#include "SpeechManager.h" // To feed reference signal
#include "SettingsManager.h"

extern SettingsManager settings;
extern SpeechManager speech;
extern void recordAudioFault(const char* source, const char* detail, int errCode);
using namespace libhelix;

static File audioFile;
static int32_t s_volume_int = 192; // Default to safe maximum (leaves ~2.5dB analog headroom against MAX98357A clipping)
static i2s_chan_handle_t s_tx_handle = NULL;
static i2s_std_config_t s_i2s_std_cfg; // Store the I2S standard config
static bool isWav = false;
static bool s_i2s_enabled = false;
static int s_fade_samples = 0;
const int FADE_LEN = 2000; // ~80ms fade-in at 24kHz (Faster attack for chimes)
static volatile bool s_is_interrupted = false;
static bool s_mp3_started = false;

// Speaker health & fault telemetry
static volatile uint32_t s_last_audio_task_beat_ms = 0;
static volatile uint32_t s_tx_write_err_count = 0;
static volatile uint32_t s_tx_write_timeout_count = 0;
static volatile int s_last_tx_write_err = ESP_OK;
static volatile uint32_t s_play_count = 0;
static volatile uint32_t s_total_bytes_written = 0;
static volatile bool s_tx_write_failed = false;
static char s_last_played_file[32] = "";

static void recoverI2STxChannel() {
    if (!s_tx_handle) return;
    if (s_i2s_enabled) {
        i2s_channel_disable(s_tx_handle);
        s_i2s_enabled = false;
    }
    i2s_channel_reconfig_std_clock(s_tx_handle, &s_i2s_std_cfg.clk_cfg);
    esp_err_t rErr = i2s_channel_enable(s_tx_handle);
    s_i2s_enabled = (rErr == ESP_OK);
    Serial.printf("[Speaker] Auto I2S TX recovery: %s (%d)\n", esp_err_to_name(rErr), rErr);
}

static int16_t s_resample_buff[4096]; // Shared buffer to save 8KB of RAM

// 2nd-order Butterworth High-Pass Filter for speaker resonance & overdrive suppression
struct BiquadHPF {
    int cutoffHz = 0;
    uint32_t currentSampleRate = 0;
    float b0 = 1.0f, b1 = 0.0f, b2 = 0.0f;
    float a1 = 0.0f, a2 = 0.0f;
    float z1 = 0.0f, z2 = 0.0f;

    void update(int cutoff, uint32_t sRate) {
        cutoffHz = cutoff;
        currentSampleRate = sRate;
        z1 = 0.0f;
        z2 = 0.0f;
        if (cutoff <= 0 || sRate == 0 || (float)cutoff >= (float)sRate * 0.45f) {
            b0 = 1.0f; b1 = 0.0f; b2 = 0.0f;
            a1 = 0.0f; a2 = 0.0f;
            return;
        }
        float w0 = 2.0f * (float)M_PI * (float)cutoff / (float)sRate;
        float cosw0 = cosf(w0);
        float sinw0 = sinf(w0);
        float alpha = sinw0 / (2.0f * 0.70710678f); // Q = 1/sqrt(2) Butterworth

        float a0 = 1.0f + alpha;
        b0 = ((1.0f + cosw0) * 0.5f) / a0;
        b1 = (-(1.0f + cosw0)) / a0;
        b2 = ((1.0f + cosw0) * 0.5f) / a0;
        a1 = (-2.0f * cosw0) / a0;
        a2 = (1.0f - alpha) / a0;
    }

    void reset() {
        z1 = 0.0f;
        z2 = 0.0f;
    }

    void processBuffer(int16_t* buffer, size_t numSamples) {
        if (cutoffHz <= 0) return;
        for (size_t i = 0; i < numSamples; i++) {
            float in = (float)buffer[i];
            float w = in - a1 * z1 - a2 * z2;
            float out = b0 * w + b1 * z1 + b2 * z2;
            z2 = z1;
            z1 = w;
            if (out > 32767.0f) out = 32767.0f;
            else if (out < -32768.0f) out = -32768.0f;
            buffer[i] = (int16_t)out;
        }
    }
};

static BiquadHPF s_hpf;

// Helix Decoder Callback
void dataCallback(MP3FrameInfo &info, int16_t *pcm_buffer, size_t len, void*) {
    if (s_is_interrupted) return; // Drop audio instantly to bypass I2S blocking during interrupt

    // Handle Stereo -> Mono conversion if needed
    if (info.nChans == 2) {
        for (size_t i = 0; i < len / 2; i++) {
            int32_t l = pcm_buffer[i * 2];
            int32_t r = pcm_buffer[i * 2 + 1];
            pcm_buffer[i] = (int16_t)((l + r) >> 1);
        }
        len /= 2; // Update length to reflect mono samples
    }

    // Apply High-Pass Filter (removes sub-bass resonance/overdrive before volume & AEC)
    if (s_hpf.currentSampleRate != (uint32_t)info.samprate) {
        s_hpf.update(s_hpf.cutoffHz, (uint32_t)info.samprate);
    }
    s_hpf.processBuffer(pcm_buffer, len);

    // 1. Apply Volume & Fade-in with Clamping
    if (s_fade_samples < FADE_LEN) {
        for (size_t i = 0; i < len; i++) {
            int32_t val;
            if (s_fade_samples < FADE_LEN) {
                int32_t fade = (s_fade_samples * 256) / FADE_LEN;
                s_fade_samples++;
                int32_t sample = pcm_buffer[i];
                val = (sample * s_volume_int * fade) >> 16;
            }
            else {
                val = ((int32_t)pcm_buffer[i] * s_volume_int) >> 8;
            }
            if (val > 32767) val = 32767;
            else if (val < -32768) val = -32768;
            pcm_buffer[i] = (int16_t)val;
        }
    }
    else {
        // Fast path for 99% of playback with clamping
        for (size_t i = 0; i < len; i++) {
            int32_t val = ((int32_t)pcm_buffer[i] * s_volume_int) >> 8;
            if (val > 32767) val = 32767;
            else if (val < -32768) val = -32768;
            pcm_buffer[i] = (int16_t)val;
        }
    }

    // 4. Feed AEC Reference (BEFORE I2S Write to prevent starvation)
    // Handle 24kHz / arbitrary -> 16kHz resampling for AEC
    if (info.samprate == 16000) {
        speech.feedReference(pcm_buffer, len);
    }
    else if (info.samprate == 24000) {
        // Fast 24kHz -> 16kHz downsampling (3 input -> 2 output)
        size_t new_len = 0;
        
        for (size_t i = 0; i < len; i += 3) {
            if (new_len >= 4096 - 2) break;
            
            // Sample 1: Copy directly (0 -> 0)
            s_resample_buff[new_len++] = pcm_buffer[i];
            
            // Sample 2: Interpolate (1.5 -> 1)
            // We take average of index 1 and 2
            if (i + 2 < len) {
                int32_t val = ((int32_t)pcm_buffer[i+1] + (int32_t)pcm_buffer[i+2]) >> 1;
                s_resample_buff[new_len++] = (int16_t)val;
            }
        }
        speech.feedReference(s_resample_buff, new_len);
    }
    else if (info.samprate > 0) {
        // Universal fixed-point phase accumulator for any other sample rate (e.g. 22050, 44100, 48000)
        uint32_t step = ((uint64_t)info.samprate << 16) / 16000;
        uint32_t phase = 0;
        size_t new_len = 0;
        while ((phase >> 16) < len && new_len < 4094) {
            s_resample_buff[new_len++] = pcm_buffer[phase >> 16];
            phase += step;
        }
        speech.feedReference(s_resample_buff, new_len);
    }

    // 2. Write to I2S (Blocking if buffer full)
    // Dynamically adjust I2S sample rate if needed
    if (s_tx_handle && s_i2s_std_cfg.clk_cfg.sample_rate_hz != info.samprate) {
        if (settings.debugMode) Serial.printf("SpeakerManager: Changing I2S sample rate from %d to %d\n", s_i2s_std_cfg.clk_cfg.sample_rate_hz, info.samprate);
        if (s_i2s_enabled) i2s_channel_disable(s_tx_handle);
        s_i2s_std_cfg.clk_cfg.sample_rate_hz = info.samprate;
        i2s_channel_reconfig_std_clock(s_tx_handle, &s_i2s_std_cfg.clk_cfg);
        i2s_channel_enable(s_tx_handle);
        s_i2s_enabled = true;
    }
    // 3. Write to I2S (Loop with bounded timeout so DMA stalls can never deadlock audioTask)
    if (s_tx_handle && s_i2s_enabled && !s_is_interrupted && !s_tx_write_failed) {
        size_t bytes_to_write = len * sizeof(int16_t);
        const uint8_t *src = (const uint8_t *)pcm_buffer;
        while (bytes_to_write > 0 && !s_is_interrupted) {
            size_t bytes_written = 0;
            esp_err_t err = i2s_channel_write(s_tx_handle, src, bytes_to_write, &bytes_written, pdMS_TO_TICKS(500));
            if (err == ESP_OK && bytes_written > 0) {
                src += bytes_written;
                bytes_to_write -= bytes_written;
                s_total_bytes_written += bytes_written;
            } else {
                s_tx_write_err_count++;
                s_last_tx_write_err = (int)err;
                if (err == ESP_ERR_TIMEOUT) s_tx_write_timeout_count++;
                Serial.printf("[Speaker] MP3 i2s_channel_write error: %s (%d)\n", esp_err_to_name(err), err);
                recordAudioFault("I2S_TX_MP3", esp_err_to_name(err), (int)err);
                recoverI2STxChannel();
                s_tx_write_failed = true;
                break;
            }
        }
    }
}

static MP3DecoderHelix mp3(dataCallback);

SpeakerManager::SpeakerManager() {
    _mutex = xSemaphoreCreateRecursiveMutex();
}

void SpeakerManager::begin() {
    // Initialize I2S for Speaker (TX) using ESP-IDF 5.x driver
    // We use I2S_NUM_0 to avoid conflict with Mic on I2S_NUM_1
    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    chan_cfg.dma_desc_num = 8;
    chan_cfg.dma_frame_num = 512; // 8 * 512 = 4096 frames (170ms at 24kHz) ensures zero buffer underruns from LittleFS reads
    chan_cfg.auto_clear_before_cb = true;  // Auto-clear DMA TX buffer to 0 before transmission on underflow
    chan_cfg.auto_clear_after_cb = false;  // Avoid redundant double-clearing in DMA ISR
    chan_cfg.allow_pd = false;             // Keep I2S clock domain powered and stable across idle periods
    i2s_new_channel(&chan_cfg, &tx_handle, NULL);

    s_i2s_std_cfg = { // Initialize the static config struct
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(24000), // Default to 24kHz (common for TTS)
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_MONO),
        .gpio_cfg = {
            .mclk = I2S_GPIO_UNUSED,
            .bclk = (gpio_num_t)SPEAKER_SCK,
            .ws = (gpio_num_t)SPEAKER_WS,
            .dout = (gpio_num_t)SPEAKER_SD,
            .din = I2S_GPIO_UNUSED,
            .invert_flags = {
                .mclk_inv = false,
                .bclk_inv = false,
                .ws_inv = false,
            },
        },
    };

    i2s_channel_init_std_mode(tx_handle, &s_i2s_std_cfg);
    i2s_channel_enable(tx_handle);
    s_i2s_enabled = true;
    
    s_tx_handle = tx_handle; // Save to static for callback
    
    mp3.begin();
    s_mp3_started = true;

    xTaskCreatePinnedToCore(
        audioTask,
        "AudioTask",
        8192,           // Stack size
        this,
        20,             // Priority 20 (High)
        NULL,
        1               // Core 1
    );
    if (settings.debugMode) Serial.println("SpeakerManager: Helix Decoder Initialized (AEC Enabled)");
    s_hpf.update(settings.speakerHpfCutoff, s_i2s_std_cfg.clk_cfg.sample_rate_hz);
    if (settings.speakerHpfCutoff > 0 && settings.debugMode) {
        Serial.printf("SpeakerManager: High-Pass Filter initialized at %d Hz\n", settings.speakerHpfCutoff);
    }
}

void SpeakerManager::setVolume(int volume) {
    if (volume < 0) volume = 0;
    if (volume > 21) volume = 21;
    // Map 0-21 slider to safe integer scale 0-192 (~75% full scale, leaving ~2.5dB analog headroom against MAX98357A rail clipping)
    s_volume_int = (volume * 192) / 21;
}

void SpeakerManager::setHpfCutoff(int cutoffHz) {
    s_hpf.update(cutoffHz, s_i2s_std_cfg.clk_cfg.sample_rate_hz);
    if (settings.debugMode) Serial.printf("SpeakerManager: High-Pass Cutoff set to %d Hz\n", cutoffHz);
}

int SpeakerManager::getHpfCutoff() {
    return s_hpf.cutoffHz;
}

void SpeakerManager::playSpeechFromFile(const char* filename) {
    s_is_interrupted = false;
    s_tx_write_failed = false;
    xSemaphoreTakeRecursive(_mutex, portMAX_DELAY);
    s_hpf.reset();     // Clear filter delay states to prevent transient clicks
    speech.resetAec(); // Clear reference ringbuffer and reset Speex adaptive filter weights
    s_play_count++;
    if (filename) strlcpy(s_last_played_file, filename, sizeof(s_last_played_file));
    
    if (settings.debugMode) Serial.printf("Playing TTS from file: %s\n", filename);
    
    // Open file first to check parameters
    if (audioFile) audioFile.close();
    audioFile = LittleFS.open(filename, "r");
    if (!audioFile || audioFile.size() < 44) {
        if (!audioFile) {
            Serial.printf("[Speaker] Failed to open audio file: %s\n", filename);
            recordAudioFault("AUDIO_OPEN", filename ? filename : "null", -1);
        } else {
            Serial.printf("[Speaker] Audio file too small (%u bytes), skipping: %s\n", (unsigned int)audioFile.size(), filename);
            recordAudioFault("AUDIO_SMALL", filename ? filename : "null", (int)audioFile.size());
        }
        if (audioFile) audioFile.close();
        _isPlaying = false;
        xSemaphoreGiveRecursive(_mutex);
        return;
    }

    String fn = String(filename);
    isWav = fn.endsWith(".wav");
    s_fade_samples = 0; // Reset fade-in counter

    // Auto-detect WAV format by inspecting RIFF header if filename doesn't end with .wav
    if (!isWav && audioFile.size() >= 12) {
        uint8_t magic[12];
        if (audioFile.read(magic, 12) == 12) {
            if (memcmp(magic, "RIFF", 4) == 0 && memcmp(&magic[8], "WAVE", 4) == 0) {
                isWav = true;
                if (settings.debugMode) Serial.println("SpeakerManager: Auto-detected WAV format via RIFF header");
            }
        }
        audioFile.seek(0);
    }

    uint32_t sampleRate = 24000; // Default
    uint32_t dataOffset = 44;

    if (isWav && audioFile) {
        // Parse RIFF WAV header and chunks dynamically
        audioFile.seek(0);
        uint8_t riffHdr[12];
        if (audioFile.read(riffHdr, 12) == 12 && memcmp(riffHdr, "RIFF", 4) == 0 && memcmp(&riffHdr[8], "WAVE", 4) == 0) {
            while (audioFile.available() >= 8) {
                uint8_t chunkHdr[8];
                if (audioFile.read(chunkHdr, 8) != 8) break;
                uint32_t chunkSize = (uint32_t)chunkHdr[4] | ((uint32_t)chunkHdr[5] << 8) | 
                                     ((uint32_t)chunkHdr[6] << 16) | ((uint32_t)chunkHdr[7] << 24);
                
                if (memcmp(chunkHdr, "fmt ", 4) == 0) {
                    uint8_t fmtBuf[16];
                    size_t toRead = (chunkSize < 16) ? chunkSize : 16;
                    if (audioFile.read(fmtBuf, toRead) == toRead) {
                        uint32_t sRate = (uint32_t)fmtBuf[4] | ((uint32_t)fmtBuf[5] << 8) | 
                                         ((uint32_t)fmtBuf[6] << 16) | ((uint32_t)fmtBuf[7] << 24);
                        if (sRate >= 8000 && sRate <= 96000) {
                            sampleRate = sRate;
                        }
                        if (settings.debugMode) Serial.printf("WAV Header: Sample Rate = %u Hz\n", sampleRate);
                    }
                    if (chunkSize > toRead) audioFile.seek(audioFile.position() + (chunkSize - toRead));
                } else if (memcmp(chunkHdr, "data", 4) == 0) {
                    dataOffset = audioFile.position();
                    break;
                } else {
                    // Skip other metadata chunks (e.g., LIST, INFO, JUNK)
                    // If chunkSize is odd, RIFF pads chunks to even byte boundaries
                    uint32_t skipSize = (chunkSize + 1) & ~1;
                    audioFile.seek(audioFile.position() + skipSize);
                }
            }
        }
        audioFile.seek(dataOffset);
    }

    if (tx_handle) {
        // Only reconfigure clock if sample rate actually changed
        if (s_i2s_std_cfg.clk_cfg.sample_rate_hz != sampleRate) {
            if (s_i2s_enabled) {
                i2s_channel_disable(tx_handle);
                s_i2s_enabled = false;
            }
            s_i2s_std_cfg.clk_cfg.sample_rate_hz = sampleRate;
            i2s_channel_reconfig_std_clock(tx_handle, &s_i2s_std_cfg.clk_cfg);
        }

        if (!s_i2s_enabled) {
            i2s_channel_enable(tx_handle);
            s_i2s_enabled = true;
        }
    }
    
    if (!isWav) {
        if (s_mp3_started) {
            mp3.end(); // Safely flush the internal decoder buffers
            s_mp3_started = false;
        }
        mp3.begin();
        s_mp3_started = true;
        audioFile.seek(0); // Reset to beginning for MP3s
    }
    
    _isPlaying = true;
    xSemaphoreGiveRecursive(_mutex);
}

void SpeakerManager::stop() {
    s_is_interrupted = true; // Signal callback to dump audio instantly
    xSemaphoreTakeRecursive(_mutex, portMAX_DELAY);
    if (s_mp3_started) {
        mp3.end(); // Clear internal decoder buffers (flushes remainder) immediately on stop
        s_mp3_started = false;
    }
    // Do NOT disable I2S here!
    // With auto_clear_after_cb = true, I2S DMA automatically streams digital silence (zeros).
    // Keeping BCLK and WS active prevents MAX98357A amplifier shutdown/wakeup pops.
    if (audioFile) audioFile.close();
    _isPlaying = false;
    s_is_interrupted = false; // Reset flag
    s_hpf.reset();            // Clear filter states
    speech.resetAec();        // Clear reference buffer when playback stops
    xSemaphoreGiveRecursive(_mutex);
}

void SpeakerManager::loop() {
    if (xSemaphoreTakeRecursive(_mutex, pdMS_TO_TICKS(10)) == pdTRUE) {
        if (_isPlaying && !s_is_interrupted) {
            bool done = false;
            if (audioFile && audioFile.available()) {
                static uint8_t buff[4096]; // 4096 is required for fast LittleFS reads and Helix decoding
                int bytesRead = audioFile.read(buff, sizeof(buff));
                if (bytesRead > 0) {
                    if (isWav) {
                        if (bytesRead & 1) bytesRead--;
                        // Handle WAV (16-bit PCM)
                        int16_t* pcm = (int16_t*)buff;
                        size_t samples = bytesRead / 2;

                        // Apply High-Pass Filter (removes sub-bass resonance/overdrive before volume & AEC)
                        if (s_hpf.currentSampleRate != s_i2s_std_cfg.clk_cfg.sample_rate_hz) {
                            s_hpf.update(s_hpf.cutoffHz, s_i2s_std_cfg.clk_cfg.sample_rate_hz);
                        }
                        s_hpf.processBuffer(pcm, samples);
                        
                        // Apply Volume & Fade-in with Clamping
                        if (s_fade_samples < FADE_LEN) {
                            for (size_t i = 0; i < samples; i++) {
                                int32_t val;
                                if (s_fade_samples < FADE_LEN) {
                                    int32_t fade = (s_fade_samples * 256) / FADE_LEN;
                                    s_fade_samples++;
                                    int32_t sample = pcm[i];
                                    val = (sample * s_volume_int * fade) >> 16;
                                }
                                else {
                                    val = ((int32_t)pcm[i] * s_volume_int) >> 8;
                                }
                                if (val > 32767) val = 32767;
                                else if (val < -32768) val = -32768;
                                pcm[i] = (int16_t)val;
                            }
                        }
                        else {
                            // Fast path for 99% of playback with clamping
                            for (size_t i = 0; i < samples; i++) {
                                int32_t val = ((int32_t)pcm[i] * s_volume_int) >> 8;
                                if (val > 32767) val = 32767;
                                else if (val < -32768) val = -32768;
                                pcm[i] = (int16_t)val;
                            }
                        }
                        
                        // Feed AEC (BEFORE I2S Write)
                        // Handle 24kHz / arbitrary -> 16kHz resampling
                        if (s_i2s_std_cfg.clk_cfg.sample_rate_hz == 16000) {
                            speech.feedReference(pcm, samples);
                        }
                        else if (s_i2s_std_cfg.clk_cfg.sample_rate_hz == 24000) {
                            size_t new_len = 0;
                            
                            for (size_t i = 0; i < samples; i += 3) {
                                if (new_len >= 4096 - 2) break;
                                
                                // Sample 1: Copy directly
                                s_resample_buff[new_len++] = pcm[i];
                                
                                // Sample 2: Interpolate
                                if (i + 2 < samples) {
                                    int32_t val = ((int32_t)pcm[i+1] + (int32_t)pcm[i+2]) >> 1;
                                    s_resample_buff[new_len++] = (int16_t)val;
                                }
                            }
                            speech.feedReference(s_resample_buff, new_len);
                        }
                        else if (s_i2s_std_cfg.clk_cfg.sample_rate_hz > 0) {
                            // Universal fixed-point phase accumulator for any other sample rate
                            uint32_t step = ((uint64_t)s_i2s_std_cfg.clk_cfg.sample_rate_hz << 16) / 16000;
                            uint32_t phase = 0;
                            size_t new_len = 0;
                            while ((phase >> 16) < samples && new_len < 4094) {
                                s_resample_buff[new_len++] = pcm[phase >> 16];
                                phase += step;
                            }
                            speech.feedReference(s_resample_buff, new_len);
                        }

                        // Write to I2S (Loop with bounded timeout so DMA stalls can never deadlock audioTask)
                        if (tx_handle && !s_is_interrupted) {
                            size_t bytes_to_write = bytesRead;
                            const uint8_t *src = (const uint8_t *)pcm;
                            while (bytes_to_write > 0 && !s_is_interrupted) {
                                size_t bytes_written = 0;
                                esp_err_t err = i2s_channel_write(tx_handle, src, bytes_to_write, &bytes_written, pdMS_TO_TICKS(500));
                                if (err == ESP_OK && bytes_written > 0) {
                                    src += bytes_written;
                                    bytes_to_write -= bytes_written;
                                    s_total_bytes_written += bytes_written;
                                } else {
                                    s_tx_write_err_count++;
                                    s_last_tx_write_err = (int)err;
                                    if (err == ESP_ERR_TIMEOUT) s_tx_write_timeout_count++;
                                    Serial.printf("[Speaker] WAV i2s_channel_write error: %s (%d)\n", esp_err_to_name(err), err);
                                    recordAudioFault("I2S_TX_WAV", esp_err_to_name(err), (int)err);
                                    recoverI2STxChannel();
                                    s_tx_write_failed = true;
                                    break;
                                }
                            }
                        }
                    } else {
                        mp3.write(buff, bytesRead);
                    }
                    if (s_tx_write_failed) {
                        done = true;
                    }
                } else {
                    // Read returned 0 or error: EOF reached
                    done = true;
                }
            } else {
                done = true;
            }

            if (done) {
                // End of file
                _isPlaying = false;
                
                if (s_mp3_started) {
                    mp3.end(); // Clean up buffer on natural finish (flushes remaining audio)
                    s_mp3_started = false;
                }

                // Do NOT disable I2S! With auto_clear_after_cb = true, DMA automatically outputs digital zeros.
                if (audioFile) audioFile.close();
                speech.resetAec(); // Clear reference buffer on natural finish
            }
        }
        xSemaphoreGiveRecursive(_mutex);
    }
}

bool SpeakerManager::isRunning() {
    return _isPlaying;
}

void SpeakerManager::resetI2S() {
    xSemaphoreTakeRecursive(_mutex, portMAX_DELAY);
    if (tx_handle) {
        if (s_i2s_enabled) {
            i2s_channel_disable(tx_handle);
            s_i2s_enabled = false;
        }
        i2s_channel_reconfig_std_clock(tx_handle, &s_i2s_std_cfg.clk_cfg);
        esp_err_t err = i2s_channel_enable(tx_handle);
        s_i2s_enabled = (err == ESP_OK);
        Serial.printf("[Speaker] I2S Reset result: %s (%d)\n", esp_err_to_name(err), err);
    }
    xSemaphoreGiveRecursive(_mutex);
}

void SpeakerManager::playTone(int freqHz, int durationMs) {
    xSemaphoreTakeRecursive(_mutex, portMAX_DELAY);
    if (!tx_handle) {
        Serial.println("[Speaker] Cannot play tone: tx_handle is NULL");
        xSemaphoreGiveRecursive(_mutex);
        return;
    }
    if (!s_i2s_enabled) {
        Serial.println("[Speaker] tx_handle was not enabled! Enabling now...");
        i2s_channel_enable(tx_handle);
        s_i2s_enabled = true;
    }

    uint32_t sampleRate = s_i2s_std_cfg.clk_cfg.sample_rate_hz;
    if (sampleRate == 0) sampleRate = 24000;
    size_t totalSamples = (sampleRate * durationMs) / 1000;

    int16_t toneBuf[256];
    float phase = 0.0f;
    float phaseInc = (2.0f * (float)M_PI * (float)freqHz) / (float)sampleRate;
    size_t samplesRemaining = totalSamples;
    size_t totalBytesWritten = 0;

    Serial.printf("[Speaker] Playing test tone: %d Hz for %d ms (Sample Rate: %d Hz)...\n", freqHz, durationMs, sampleRate);

    while (samplesRemaining > 0) {
        size_t chunk = (samplesRemaining < 256) ? samplesRemaining : 256;
        for (size_t i = 0; i < chunk; i++) {
            float s = sinf(phase);
            phase += phaseInc;
            if (phase >= 2.0f * (float)M_PI) phase -= 2.0f * (float)M_PI;
            int32_t val = (int32_t)(s * 16000.0f * (float)s_volume_int / 192.0f);
            if (val > 32767) val = 32767;
            else if (val < -32768) val = -32768;
            toneBuf[i] = (int16_t)val;
        }

        size_t bytesToWrite = chunk * sizeof(int16_t);
        size_t bytesWritten = 0;
        esp_err_t err = i2s_channel_write(tx_handle, toneBuf, bytesToWrite, &bytesWritten, pdMS_TO_TICKS(500));
        if (err != ESP_OK) {
            Serial.printf("[Speaker] Tone i2s_channel_write FAILED: %s (%d)\n", esp_err_to_name(err), err);
            break;
        }
        totalBytesWritten += bytesWritten;
        samplesRemaining -= chunk;
    }

    Serial.printf("[Speaker] Tone finished. Total bytes sent to I2S DMA: %u bytes\n", (unsigned int)totalBytesWritten);
    xSemaphoreGiveRecursive(_mutex);
}

SpeakerHealth SpeakerManager::getHealth() {
    SpeakerHealth h;
    h.isPlaying = _isPlaying;
    h.i2sEnabled = s_i2s_enabled;
    h.isInterrupted = s_is_interrupted;
    h.sampleRateHz = s_i2s_std_cfg.clk_cfg.sample_rate_hz;
    h.lastTaskBeatMs = s_last_audio_task_beat_ms;
    h.writeErrorCount = s_tx_write_err_count;
    h.writeTimeoutCount = s_tx_write_timeout_count;
    h.lastWriteErr = s_last_tx_write_err;
    h.playCount = s_play_count;
    h.totalBytesWritten = s_total_bytes_written;
    strlcpy(h.lastFile, s_last_played_file, sizeof(h.lastFile));
    return h;
}

void SpeakerManager::audioTask(void* parameter) {
    SpeakerManager* manager = static_cast<SpeakerManager*>(parameter);
    while (true) {
        s_last_audio_task_beat_ms = millis();
        if (manager->isRunning() && !s_is_interrupted) {
            manager->loop();
            // No delay here to keep I2S buffer full (prevents stuttering)
        }
        else {
            vTaskDelay(pdMS_TO_TICKS(10)); // Sleep when idle
        }
    }
}