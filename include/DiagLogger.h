#pragma once

#include <Arduino.h>
#include <SPIFFS.h>
#include <esp_system.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>

class DiagLogger {
public:
    static constexpr const char* LOG_PATH = "/diag.log";
    static constexpr size_t MAX_FILE_SIZE = 48 * 1024;   // 48 KB cap (well inside 128 KB SPIFFS)
    static constexpr size_t RAM_FLUSH_THRESHOLD = 1536;  // Flush to SPIFFS every ~1.5 KB
    static constexpr uint32_t RAM_FLUSH_INTERVAL_MS = 30000; // Or every 30s

    static DiagLogger& instance() {
        static DiagLogger s_inst;
        return s_inst;
    }

    static const char* resetReasonStr(esp_reset_reason_t r) {
        switch (r) {
            case ESP_RST_POWERON:   return "POWERON";
            case ESP_RST_EXT:       return "EXT_PIN";
            case ESP_RST_SW:        return "SW_RESET";
            case ESP_RST_PANIC:     return "PANIC_CRASH";
            case ESP_RST_INT_WDT:   return "INT_WDT";
            case ESP_RST_TASK_WDT:  return "TASK_WDT";
            case ESP_RST_WDT:       return "OTHER_WDT";
            case ESP_RST_DEEPSLEEP: return "DEEPSLEEP";
            case ESP_RST_BROWNOUT:  return "BROWNOUT";
            case ESP_RST_SDIO:      return "SDIO";
            default:                return "UNKNOWN";
        }
    }

    bool init() {
        if (!m_mutex) {
            m_mutex = xSemaphoreCreateMutex();
        }
        m_resetReason = esp_reset_reason();
        m_spiffsReady = SPIFFS.begin(true); // format on first mount if needed
        if (m_spiffsReady) {
            Serial.printf("[DiagLog] SPIFFS mounted (total: %u KB, used: %u KB). Reset reason: %s\n",
                          (unsigned int)(SPIFFS.totalBytes() / 1024),
                          (unsigned int)(SPIFFS.usedBytes() / 1024),
                          resetReasonStr(m_resetReason));
            // If a previous log exists (e.g. survived a crash/reboot), append a boot marker
            if (SPIFFS.exists(LOG_PATH)) {
                File f = SPIFFS.open(LOG_PATH, FILE_APPEND);
                if (f) {
                    if (f.size() < MAX_FILE_SIZE) {
                        f.printf("\n=== [REBOOT] Reset reason: %s | FreeHeap: %u B ===\n",
                                 resetReasonStr(m_resetReason), (unsigned int)ESP.getFreeHeap());
                    }
                    f.close();
                }
            }
        } else {
            Serial.println("[DiagLog] WARNING: SPIFFS mount failed!");
        }
        return m_spiffsReady;
    }

    esp_reset_reason_t getResetReason() const { return m_resetReason; }
    const char* getResetReasonName() const { return resetReasonStr(m_resetReason); }
    bool isSpiffsReady() const { return m_spiffsReady; }

    bool isRecording() const { return m_recording; }
    int64_t getTargetChatId() const { return m_targetChatId; }
    uint32_t getDurationMs() const { return m_durationMs; }

    uint32_t getElapsedMs() const {
        return m_recording ? (millis() - m_startMs) : 0;
    }

    uint32_t getRemainingSec() const {
        if (!m_recording) return 0;
        uint32_t elapsed = millis() - m_startMs;
        if (elapsed >= m_durationMs) return 0;
        return (m_durationMs - elapsed) / 1000;
    }

    bool isSessionExpired() const {
        return m_recording && ((millis() - m_startMs) >= m_durationMs);
    }

    bool startRecording(uint32_t durationMinutes, int64_t chatId) {
        if (!m_spiffsReady) return false;
        if (durationMinutes < 1) durationMinutes = 1;
        if (durationMinutes > 60) durationMinutes = 60;

        if (m_mutex && xSemaphoreTake(m_mutex, pdMS_TO_TICKS(200)) == pdTRUE) {
            m_ramBuf = "";
            m_ramBuf.reserve(2048);

            // Start fresh log file
            if (SPIFFS.exists(LOG_PATH)) {
                SPIFFS.remove(LOG_PATH);
            }
            File f = SPIFFS.open(LOG_PATH, FILE_WRITE);
            if (!f) {
                xSemaphoreGive(m_mutex);
                return false;
            }
            f.printf("=== Universal BMS Monitor Diagnostic Log ===\n");
            f.printf("Duration: %u min | Boot Uptime: %u s | Last Reset: %s\n",
                     (unsigned int)durationMinutes,
                     (unsigned int)(millis() / 1000),
                     resetReasonStr(m_resetReason));
            f.printf("FreeHeap: %u B | MinFreeHeap: %u B\n",
                     (unsigned int)ESP.getFreeHeap(),
                     (unsigned int)ESP.getMinFreeHeap());
            f.printf("--------------------------------------------\n");
            f.close();

            m_startMs = millis();
            m_lastFlushMs = m_startMs;
            m_durationMs = durationMinutes * 60UL * 1000UL;
            m_targetChatId = chatId;
            m_recording = true;
            m_truncated = false;
            xSemaphoreGive(m_mutex);
            return true;
        }
        return false;
    }

    void stopRecording() {
        flush();
        m_recording = false;
    }

    void logf(const char* tag, const char* fmt, ...) {
        if (!m_recording || !m_spiffsReady) return;

        char msgBuf[220];
        va_list args;
        va_start(args, fmt);
        vsnprintf(msgBuf, sizeof(msgBuf), fmt, args);
        va_end(args);

        uint32_t sec = millis() / 1000;
        uint32_t ms = millis() % 1000;
        char line[260];
        snprintf(line, sizeof(line), "[%05u.%03u][%s] %s\n",
                 (unsigned int)sec, (unsigned int)ms, tag, msgBuf);

        bool needFlush = false;
        if (m_mutex && xSemaphoreTake(m_mutex, pdMS_TO_TICKS(30)) == pdTRUE) {
            if (m_ramBuf.length() + strlen(line) < 3072) {
                m_ramBuf += line;
            }
            if (m_ramBuf.length() >= RAM_FLUSH_THRESHOLD || (millis() - m_lastFlushMs >= RAM_FLUSH_INTERVAL_MS)) {
                needFlush = true;
            }
            xSemaphoreGive(m_mutex);
        }

        if (needFlush) {
            flush();
        }
    }

    void flush() {
        if (!m_spiffsReady) return;
        String toWrite;
        if (m_mutex && xSemaphoreTake(m_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
            if (m_ramBuf.length() == 0) {
                xSemaphoreGive(m_mutex);
                return;
            }
            toWrite = m_ramBuf;
            m_ramBuf = "";
            m_lastFlushMs = millis();

            File f = SPIFFS.open(LOG_PATH, FILE_APPEND);
            if (f) {
                if (f.size() + toWrite.length() <= MAX_FILE_SIZE) {
                    f.print(toWrite);
                } else if (!m_truncated) {
                    m_truncated = true;
                    f.println("\n[DiagLog] MAX_FILE_SIZE (48KB) reached, further entries truncated.");
                }
                f.close();
            }
            xSemaphoreGive(m_mutex);
        }
    }

    bool hasLogFile() {
        if (!m_spiffsReady) return false;
        flush();
        return SPIFFS.exists(LOG_PATH);
    }

    size_t getLogSize() {
        if (!m_spiffsReady) return 0;
        flush();
        if (!SPIFFS.exists(LOG_PATH)) return 0;
        File f = SPIFFS.open(LOG_PATH, FILE_READ);
        if (!f) return 0;
        size_t sz = f.size();
        f.close();
        return sz;
    }

    void clearLogFile() {
        if (!m_spiffsReady) return;
        if (m_mutex && xSemaphoreTake(m_mutex, pdMS_TO_TICKS(200)) == pdTRUE) {
            m_ramBuf = "";
            if (SPIFFS.exists(LOG_PATH)) {
                SPIFFS.remove(LOG_PATH);
            }
            xSemaphoreGive(m_mutex);
        }
    }

private:
    DiagLogger() {}
    SemaphoreHandle_t m_mutex = nullptr;
    esp_reset_reason_t m_resetReason = ESP_RST_UNKNOWN;
    bool m_spiffsReady = false;
    volatile bool m_recording = false;
    bool m_truncated = false;
    uint32_t m_startMs = 0;
    uint32_t m_lastFlushMs = 0;
    uint32_t m_durationMs = 0;
    int64_t m_targetChatId = 0;
    String m_ramBuf;
};

#define DIAG_LOG(tag, fmt, ...) DiagLogger::instance().logf(tag, fmt, ##__VA_ARGS__)
