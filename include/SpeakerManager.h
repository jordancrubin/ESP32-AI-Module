#pragma once
#include <Arduino.h>
#include "Config.h"
#include <driver/i2s_std.h>

struct SpeakerHealth {
    bool isPlaying;
    bool i2sEnabled;
    bool isInterrupted;
    uint32_t sampleRateHz;
    uint32_t lastTaskBeatMs;
    uint32_t writeErrorCount;
    uint32_t writeTimeoutCount;
    int lastWriteErr;
    uint32_t playCount;
    uint32_t totalBytesWritten;
    char lastFile[32];
};

class SpeakerManager {
public:
    SpeakerManager();
    void begin();
    void playSpeechFromFile(const char* filename);
    void setVolume(int volume);
    void setHpfCutoff(int cutoffHz);
    int getHpfCutoff();
    void stop();
    void loop();
    bool isRunning();
    void playTone(int freqHz, int durationMs);
    void resetI2S();
    SpeakerHealth getHealth();

private:
    static void audioTask(void* parameter);
    SemaphoreHandle_t _mutex;
    volatile bool _isPlaying = false;
    i2s_chan_handle_t tx_handle = NULL; // I2S Transmit Handle
};