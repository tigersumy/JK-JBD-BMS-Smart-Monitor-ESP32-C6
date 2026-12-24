#pragma once

#include <Arduino.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <ArduinoJson.h>
#include <Update.h>

#include "Config.h"
#include "BmsBleClient.h"
#include "DiagLogger.h"

class TelegramBotClient {
public:
    TelegramBotClient() {}

    void init(BmsBleClient* bleClient) {
        m_bleClient = bleClient;
        reloadConfig();

        // Create dedicated FreeRTOS worker task with lower priority (1)
        // so BLE Central Task (priority 2) always has precedence on RF radio
        xTaskCreate(
            [](void* param) {
                TelegramBotClient* self = static_cast<TelegramBotClient*>(param);
                self->workerLoop();
            },
            "tg_worker",
            10240,
            this,
            1,
            &m_taskHandle
        );
        Serial.println("[Telegram] Background worker task initialized (Priority 1, 10KB stack)");
    }

    void reloadConfig() {
        m_config = ConfigManager::loadTelegram();
        Serial.printf("[Telegram] Config loaded -> Enabled: %s, Token: %s, Authorized IDs: '%s', Alerts: %s (ΔV>%umV, T>%d°C, SOC<%u%%)\n",
                      m_config.enabled ? "YES" : "NO",
                      m_config.bot_token.length() > 6 ? (m_config.bot_token.substring(0, 6) + "...").c_str() : "EMPTY",
                      m_config.chat_ids.c_str(),
                      m_config.alerts_enabled ? "YES" : "NO",
                      m_config.alert_delta_mv,
                      m_config.alert_temp_c,
                      m_config.alert_low_soc);
    }

    bool isEnabled() const { return m_config.enabled && m_config.bot_token.length() > 0; }
    const TelegramConfig& getConfig() const { return m_config; }

    // Test send message from Web UI (supports testing credentials directly from form)
    bool sendTestNotification(String& outError, const String& overrideToken = "", const String& overrideChats = "") {
        String token = overrideToken.length() > 0 ? overrideToken : m_config.bot_token;
        String chats = overrideChats.length() > 0 ? overrideChats : m_config.chat_ids;
        token.trim();
        chats.trim();

        if (token.length() == 0) {
            outError = "Токен Telegram-бота порожній! Введіть токен від @BotFather.";
            return false;
        }
        if (chats.length() == 0) {
            outError = "Не вказано Telegram User ID!";
            return false;
        }
        if (WiFi.status() != WL_CONNECTED) {
            outError = "ESP32 не підключена до Wi-Fi або відсутній вихід в інтернет!";
            return false;
        }

        String msg = "🔔 <b>Тестове сповіщення від Universal BMS Monitor!</b>\n\n"
                     "✅ ESP32-C6 успішно підключено до Telegram Bot API.\n"
                     "Готовий до моніторингу та діагностики BMS.";

        bool anySuccess = false;
        String lastErr = "";
        int start = 0;
        while (start < chats.length()) {
            int sep = chats.indexOf(',', start);
            if (sep == -1) sep = chats.indexOf(' ', start);
            if (sep == -1) sep = chats.indexOf(';', start);
            if (sep == -1) sep = chats.length();

            String idStr = chats.substring(start, sep);
            idStr.trim();
            if (idStr.length() > 0) {
                int64_t chatId = strtoll(idStr.c_str(), nullptr, 10);
                if (chatId != 0) {
                    String tgErr;
                    if (sendMessage(chatId, msg, "", "HTML", token, &tgErr)) {
                        anySuccess = true;
                    } else {
                        lastErr = tgErr;
                    }
                }
            }
            start = sep + 1;
        }

        if (!anySuccess) {
            outError = lastErr.length() > 0 ? lastErr : "Не вдалося доставити повідомлення. Перевірте токен та User ID.";
            return false;
        }
        return true;
    }

private:
    BmsBleClient* m_bleClient = nullptr;
    TelegramConfig m_config;
    TaskHandle_t m_taskHandle = nullptr;
    int32_t m_lastUpdateId = 0;

    // Alert monitoring state
    bool m_alertDeltaActive = false;
    uint32_t m_lastDeltaAlertTime = 0;
    uint8_t m_deltaStreak = 0;

    bool m_alertTempActive = false;
    uint32_t m_lastTempAlertTime = 0;
    uint8_t m_tempStreak = 0;

    bool m_alertLowSocActive = false;
    uint32_t m_lastLowSocAlertTime = 0;
    uint8_t m_lowSocStreak = 0;

    bool m_alertBleDisconnectActive = false;
    uint32_t m_bleDisconnectStartTime = 0;
    bool m_wasBleConnected = false;

    // SOC milestone notification state (edge-triggered with 3% hysteresis)
    bool m_socTrackerInitialized = false;
    bool m_socHighSent = false;
    bool m_socMidSent  = false;
    bool m_socLowSent  = false;
    static const uint8_t SOC_HYSTERESIS_PCT = 3;

    // Adaptive polling & periodic diagnostic snapshot
    uint32_t m_lastUserActivityMs = 0;
    uint32_t m_lastDiagSnapshotMs = 0;

    // Cooldown interval for recurring critical alerts (15 minutes)
    static const uint32_t ALERT_COOLDOWN_MS = 15 * 60 * 1000;

    // Chip-specific OTA constants
#if defined(CONFIG_IDF_TARGET_ESP32C6)
    static constexpr uint16_t EXPECTED_CHIP_ID = 0x000D;
    static constexpr const char* CHIP_NAME = "ESP32-C6";
    static constexpr const char* GITHUB_OTA_URL = "https://raw.githubusercontent.com/tigersumy/JK-JBD-BMS-Smart-Monitor-ESP32-C6/main/bin/esp32c6_universal_bms_monitor_app.bin";
#elif defined(CONFIG_IDF_TARGET_ESP32S3)
    static constexpr uint16_t EXPECTED_CHIP_ID = 0x0009;
    static constexpr const char* CHIP_NAME = "ESP32-S3";
    static constexpr const char* GITHUB_OTA_URL = "https://raw.githubusercontent.com/tigersumy/JK-JBD-BMS-Smart-Monitor-ESP32-C6/main/bin/esp32s3_universal_bms_monitor_app.bin";
#else
    static constexpr uint16_t EXPECTED_CHIP_ID = 0x0000;
    static constexpr const char* CHIP_NAME = "ESP32";
    static constexpr const char* GITHUB_OTA_URL = "";
#endif

    // Pending Telegram OTA state
    enum PendingOtaType : uint8_t { OTA_NONE = 0, OTA_TG_FILE = 1, OTA_URL = 2 };
    PendingOtaType m_pendingOtaType = OTA_NONE;
    String   m_pendingOtaRef = "";     // Telegram file_id or HTTPS URL
    String   m_pendingOtaName = "";    // Filename for display
    size_t   m_pendingOtaSize = 0;     // Expected size (0 if URL)
    int64_t  m_pendingOtaChatId = 0;
    uint32_t m_pendingOtaTime = 0;
    static const uint32_t OTA_CONFIRM_TIMEOUT_MS = 5 * 60 * 1000;

    void clearPendingOta() {
        m_pendingOtaType = OTA_NONE;
        m_pendingOtaRef = "";
        m_pendingOtaName = "";
        m_pendingOtaSize = 0;
        m_pendingOtaChatId = 0;
        m_pendingOtaTime = 0;
    }

    void workerLoop() {
        while (true) {
            if (!isEnabled() || WiFi.status() != WL_CONNECTED) {
                vTaskDelay(pdMS_TO_TICKS(3000));
                continue;
            }

            // 1. Process incoming commands & inline button callbacks
            pollUpdates();

            // 2. Check for critical alerts (Delta V, Temp, SOC, Disconnect)
            if (m_config.alerts_enabled) {
                checkAlerts();
            }

            // 2b. Check configurable SOC milestone notifications (e.g. 90%, 50%, 20%)
            checkSocMilestones();

            // 3. Diagnostic logger periodic snapshot & auto-upload when timer expires
            if (DiagLogger::instance().isRecording()) {
                uint32_t now = millis();
                if (now - m_lastDiagSnapshotMs >= 30000) {
                    m_lastDiagSnapshotMs = now;
                    logHealthSnapshot();
                }
                if (DiagLogger::instance().isSessionExpired()) {
                    int64_t targetChat = DiagLogger::instance().getTargetChatId();
                    DiagLogger::instance().stopRecording();
                    if (targetChat != 0) {
                        String fname = "bms_diag_" + String(millis() / 1000) + "s.txt";
                        String cap = "📋 Автоматичний діагностичний лог завершено (" +
                                     String(DiagLogger::instance().getLogSize() / 1024.0f, 1) + " KB).";
                        if (!sendLogDocument(targetChat, fname, cap)) {
                            sendMessage(targetChat, "⚠️ Запис логу завершено, але не вдалося надіслати файл. Спробуйте /log -> Надіслати файл зараз.");
                        }
                    }
                }
            }

            // Adaptive polling: fast (3s) for 60s after user interaction, calm (12s) when idle.
            // Cuts TLS handshakes 3x on single-radio ESP32-C6 to protect BLE link stability!
            bool userActive = (m_lastUserActivityMs > 0) && ((millis() - m_lastUserActivityMs) < 60000);
            vTaskDelay(pdMS_TO_TICKS(userActive ? 3000 : 12000));
        }
    }

    void logHealthSnapshot() {
        if (!m_bleClient) return;
        BmsTelemetry t = m_bleClient->getTelemetry();
        DIAG_LOG("STAT", "V=%.2f I=%.2f SOC=%.0f dV=%.0fmV valid=%d | BLE=%d rssi=%d rx=%u crc=%u reconn=%u lastDisc=%d | WiFi=%ddBm Heap=%u/%u",
                 t.total_voltage, t.current, t.soc, t.delta_cell_v * 1000.0f, (int)t.has_valid_data,
                 (int)t.connected, m_bleClient->getBleRssi(),
                 (unsigned int)m_bleClient->getRxOkCount(),
                 (unsigned int)m_bleClient->getRxCrcErrCount(),
                 (unsigned int)m_bleClient->getReconnectCount(),
                 m_bleClient->getLastDisconnectReason(),
                 WiFi.RSSI(),
                 (unsigned int)ESP.getFreeHeap(),
                 (unsigned int)ESP.getMinFreeHeap());
    }

    // Check if chat_id is present in comma/space-separated list
    bool isAuthorized(int64_t chatId) {
        if (m_config.chat_ids.length() == 0) return false;
        String idStr = String(chatId);
        int start = 0;
        while (start < m_config.chat_ids.length()) {
            int sep = m_config.chat_ids.indexOf(',', start);
            if (sep == -1) sep = m_config.chat_ids.indexOf(' ', start);
            if (sep == -1) sep = m_config.chat_ids.indexOf(';', start);
            if (sep == -1) sep = m_config.chat_ids.length();

            String token = m_config.chat_ids.substring(start, sep);
            token.trim();
            if (token == idStr) return true;
            start = sep + 1;
        }
        return false;
    }

    // Broadcast message to all authorized IDs
    bool broadcast(const String& message, const String& replyMarkup = "") {
        if (m_config.chat_ids.length() == 0) return false;
        bool anySuccess = false;
        int start = 0;
        while (start < m_config.chat_ids.length()) {
            int sep = m_config.chat_ids.indexOf(',', start);
            if (sep == -1) sep = m_config.chat_ids.indexOf(' ', start);
            if (sep == -1) sep = m_config.chat_ids.indexOf(';', start);
            if (sep == -1) sep = m_config.chat_ids.length();

            String token = m_config.chat_ids.substring(start, sep);
            token.trim();
            if (token.length() > 0) {
                int64_t chatId = strtoll(token.c_str(), nullptr, 10);
                if (chatId != 0) {
                    if (sendMessage(chatId, message, replyMarkup)) {
                        anySuccess = true;
                    }
                }
            }
            start = sep + 1;
        }
        return anySuccess;
    }

    // Low-level HTTPS API call to Telegram
    String sendApiRequest(const String& method, const String& jsonPayload, const String& overrideToken = "") {
        String token = overrideToken.length() > 0 ? overrideToken : m_config.bot_token;
        if (WiFi.status() != WL_CONNECTED || token.length() == 0) {
            return "";
        }

        WiFiClientSecure client;
        client.setInsecure(); // No heavy CA certificates in RAM
        client.setTimeout(5000);

        HTTPClient http;
        String url = "https://api.telegram.org/bot" + token + "/" + method;
        http.begin(client, url);
        http.addHeader("Content-Type", "application/json");

        int httpCode = http.POST(jsonPayload);
        String response = "";
        if (httpCode > 0) {
            response = http.getString();
        } else {
            Serial.printf("[Telegram] HTTP POST '%s' failed, err: %s\n", method.c_str(), http.errorToString(httpCode).c_str());
            DIAG_LOG("TG", "HTTP POST '%s' err=%d (%s)", method.c_str(), httpCode, http.errorToString(httpCode).c_str());
        }
        http.end(); // Closes socket and frees mbedTLS buffers immediately
        return response;
    }

    // Stream a SPIFFS file to Telegram via multipart/form-data sendDocument
    bool sendLogDocument(int64_t chatId, const String& fileName, const String& caption) {
        if (WiFi.status() != WL_CONNECTED || m_config.bot_token.length() == 0) return false;
        if (!DiagLogger::instance().hasLogFile()) return false;

        File f = SPIFFS.open(DiagLogger::LOG_PATH, FILE_READ);
        if (!f || f.size() == 0) {
            if (f) f.close();
            return false;
        }
        size_t fileSize = f.size();

        String boundary = "----ESP32BMSLogBoundary7MA4YWxk";
        String head = "";
        head += "--" + boundary + "\r\n";
        head += "Content-Disposition: form-data; name=\"chat_id\"\r\n\r\n";
        head += String(chatId) + "\r\n";
        if (caption.length() > 0) {
            head += "--" + boundary + "\r\n";
            head += "Content-Disposition: form-data; name=\"caption\"\r\n\r\n";
            head += caption + "\r\n";
        }
        head += "--" + boundary + "\r\n";
        head += "Content-Disposition: form-data; name=\"document\"; filename=\"" + fileName + "\"\r\n";
        head += "Content-Type: text/plain\r\n\r\n";

        String tail = "\r\n--" + boundary + "--\r\n";
        size_t totalLen = head.length() + fileSize + tail.length();

        WiFiClientSecure client;
        client.setInsecure();
        client.setTimeout(15000);

        if (!client.connect("api.telegram.org", 443)) {
            f.close();
            return false;
        }

        String reqHdr = "POST /bot" + m_config.bot_token + "/sendDocument HTTP/1.1\r\n";
        reqHdr += "Host: api.telegram.org\r\n";
        reqHdr += "Content-Type: multipart/form-data; boundary=" + boundary + "\r\n";
        reqHdr += "Content-Length: " + String(totalLen) + "\r\n";
        reqHdr += "Connection: close\r\n\r\n";

        client.print(reqHdr);
        client.print(head);

        uint8_t buf[1024];
        while (f.available()) {
            size_t n = f.read(buf, sizeof(buf));
            if (n > 0) {
                client.write(buf, n);
            }
            vTaskDelay(1);
        }
        f.close();
        client.print(tail);

        // Read HTTP status line
        String statusLine = client.readStringUntil('\n');
        client.stop();
        return (statusLine.indexOf("200") >= 0);
    }

    bool sendMessage(int64_t chatId, const String& text, const String& replyMarkupJson = "", const String& parseMode = "HTML", const String& overrideToken = "", String* outApiError = nullptr) {
        JsonDocument doc;
        doc["chat_id"] = chatId;
        doc["text"] = text;
        doc["parse_mode"] = parseMode;
        doc["disable_web_page_preview"] = true;

        if (replyMarkupJson.length() > 0) {
            JsonDocument markupDoc;
            DeserializationError err = deserializeJson(markupDoc, replyMarkupJson);
            if (!err) {
                doc["reply_markup"] = markupDoc;
            }
        }

        String payload;
        serializeJson(doc, payload);
        String resp = sendApiRequest("sendMessage", payload, overrideToken);

        JsonDocument resDoc;
        DeserializationError dErr = deserializeJson(resDoc, resp);
        if (dErr) {
            if (outApiError) *outApiError = "Не вдалося розібрати відповідь від Telegram API.";
            return false;
        }

        bool ok = resDoc["ok"].as<bool>();
        if (!ok && outApiError) {
            String desc = resDoc["description"].as<String>();
            if (desc.indexOf("chat not found") != -1) {
                *outApiError = "Чат не знайдено! Відкрийте в Telegram вашого бота та натисніть кнопку START (Розпочати), після чого натисніть 'Тест сповіщення' знову.";
            } else if (desc.indexOf("Unauthorized") != -1) {
                *outApiError = "Невірний токен бота (Unauthorized)! Перевірте правильність токена від @BotFather.";
            } else if (desc.length() > 0) {
                *outApiError = desc;
            } else {
                *outApiError = "Помилка доставки повідомлення через Telegram API.";
            }
        }
        return ok;
    }

    bool editMessageText(int64_t chatId, int32_t messageId, const String& text, const String& replyMarkupJson = "", const String& parseMode = "HTML") {
        JsonDocument doc;
        doc["chat_id"] = chatId;
        doc["message_id"] = messageId;
        doc["text"] = text;
        doc["parse_mode"] = parseMode;
        doc["disable_web_page_preview"] = true;

        if (replyMarkupJson.length() > 0) {
            JsonDocument markupDoc;
            DeserializationError err = deserializeJson(markupDoc, replyMarkupJson);
            if (!err) {
                doc["reply_markup"] = markupDoc;
            }
        }

        String payload;
        serializeJson(doc, payload);
        String resp = sendApiRequest("editMessageText", payload);

        JsonDocument resDoc;
        deserializeJson(resDoc, resp);
        return resDoc["ok"].as<bool>();
    }

    bool answerCallbackQuery(const String& callbackQueryId, const String& text = "", bool showAlert = false) {
        JsonDocument doc;
        doc["callback_query_id"] = callbackQueryId;
        if (text.length() > 0) doc["text"] = text;
        doc["show_alert"] = showAlert;

        String payload;
        serializeJson(doc, payload);
        String resp = sendApiRequest("answerCallbackQuery", payload);
        return true;
    }

    // Helper string formatters
    static String getBmsTypeName(uint8_t type) {
        switch (type) {
            case BMS_TYPE_JK: return "JK-BMS";
            case BMS_TYPE_JBD: return "JBD-BMS";
            case BMS_TYPE_DALY: return "Daly-BMS";
            case BMS_TYPE_ANT: return "Ant-BMS";
            case BMS_TYPE_REDODO: return "Redodo/LiTime";
            default: return "Auto";
        }
    }

    String buildStatusMessage() {
        if (!m_bleClient) return "⚠️ Клієнт BMS недоступний.";
        BmsTelemetry telem = m_bleClient->getTelemetry();
        const AppConfig& cfg = m_bleClient->getConfig();

        String bmsName = telem.device_name.length() > 0 ? telem.device_name : (cfg.bms_name.length() > 0 ? cfg.bms_name : "BMS Battery");
        String bmsType = (telem.bms_type.length() > 0 && telem.bms_type != "None") ? telem.bms_type : getBmsTypeName(cfg.bms_type);

        String msg = "📊 <b>Стан батареї — " + bmsName + "</b>\n";
        msg += "• Тип: <code>" + bmsType + "</code> | MAC: <code>" + (telem.mac_address.length() > 0 ? telem.mac_address : cfg.bms_mac) + "</code>\n";
        msg += "• Зв'язок BLE: " + String(telem.connected ? "🟢 Підключено" : "🔴 Відключено") + "\n\n";

        if (!telem.connected) {
            msg += "⚠️ <i>Очікування підключення Bluetooth до BMS...</i>\n";
            return msg;
        }

        // Key metrics
        msg += "⚡ <b>Напруга АКБ:</b> <code>" + String(telem.total_voltage, 2) + " V</code>\n";
        msg += "🔌 <b>Струм:</b> <code>" + String(telem.current >= 0 ? "+" : "") + String(telem.current, 2) + " A</code>\n";
        msg += "💡 <b>Потужність:</b> <code>" + String(telem.power >= 0 ? "+" : "") + String(telem.power, 1) + " W</code>\n";
        msg += "🔋 <b>Заряд (SOC):</b> <code>" + String(telem.soc) + "%</code> (" + String(telem.capacity_remain, 1) + " / " + String(telem.capacity_nominal, 1) + " Ah)\n";
        msg += "🔄 <b>Циклів:</b> <code>" + String(telem.cycle_count) + "</code>\n\n";

        // Imbalance & Cells summary
        uint8_t count = cfg.cell_count > 0 ? cfg.cell_count : (telem.cell_count > 0 ? telem.cell_count : 8);
        float deltaMv = telem.delta_cell_v * 1000.0f;
        String deltaIcon = (deltaMv >= 100.0f) ? "🚨 " : (deltaMv >= 50.0f ? "⚠️ " : "✅ ");
        msg += "📐 <b>Дисбаланс ΔV:</b> " + deltaIcon + "<code>" + String(deltaMv, 0) + " mV</code>\n";
        msg += "• Min: C" + String(telem.min_cell_idx) + " (<code>" + String(telem.min_cell_v, 3) + " V</code>) 🔻\n";
        msg += "• Max: C" + String(telem.max_cell_idx) + " (<code>" + String(telem.max_cell_v, 3) + " V</code>) 🔺\n\n";

        // Temperatures
        msg += "🌡️ <b>Температури:</b>\n";
        msg += "• MOS: <code>" + String(telem.temp_mos, 1) + "°C</code> | Т1: <code>" + String(telem.temp_sensor1, 1) + "°C</code> | Т2: <code>" + String(telem.temp_sensor2, 1) + "°C</code>\n\n";

        // Switches & Balancer
        msg += "⚙️ <b>Стан ключів:</b>\n";
        msg += "• Заряд (CHG): " + String(telem.switch_charging ? "🟢 УВІМК" : "🔴 ВИМК") + "\n";
        msg += "• Розряд (DSG): " + String(telem.switch_discharging ? "🟢 УВІМК" : "🔴 ВИМК") + "\n";
        msg += "• Балансир: " + String(telem.switch_balancer ? "🟢 УВІМК" : "⚪ ВИМК");
        if (telem.balancing_active) {
            msg += " (⚡ Активний: " + String(telem.balancing_current, 2) + "A)";
        }
        msg += "\n";

        if (telem.errors_str.length() > 0) {
            msg += "\n🚨 <b>Захисти / Помилки:</b> <code>" + telem.errors_str + "</code>\n";
        }

        return msg;
    }

    String buildStatusKeyboard() {
        return "{\"inline_keyboard\":["
               "[{\"text\":\"🔄 Оновити\",\"callback_data\":\"status_refresh\"},"
               "{\"text\":\"🔋 Комірки\",\"callback_data\":\"show_cells\"}],"
               "[{\"text\":\"⚡ Керування ключами\",\"callback_data\":\"show_control\"},"
               "{\"text\":\"🔔 Сповіщення\",\"callback_data\":\"show_alerts\"}]"
               "]}";
    }

    String buildCellsMessage() {
        if (!m_bleClient) return "⚠️ Клієнт BMS недоступний.";
        BmsTelemetry telem = m_bleClient->getTelemetry();
        const AppConfig& cfg = m_bleClient->getConfig();
        uint8_t count = cfg.cell_count > 0 ? cfg.cell_count : (telem.cell_count > 0 ? telem.cell_count : 8);

        String msg = "🔋 <b>Напруга комірок (" + String(count) + "S):</b>\n<pre>\n";
        for (uint8_t i = 0; i < count; i++) {
            float v = (i < 32) ? telem.cell_voltages[i] : 0.0f;
            char buf[32];
            snprintf(buf, sizeof(buf), "C%02u: %.3f V", i + 1, v);
            msg += buf;
            if (telem.min_cell_idx > 0 && (i + 1) == telem.min_cell_idx) msg += " 🔻";
            else if (telem.max_cell_idx > 0 && (i + 1) == telem.max_cell_idx) msg += " 🔺";
            else if (telem.balancing_active && (telem.balancing_mask & (1UL << i))) msg += " ⚡";
            msg += "\n";
        }
        msg += "</pre>\n";

        float deltaMv = telem.delta_cell_v * 1000.0f;
        String deltaIcon = (deltaMv >= 100.0f) ? "🚨 " : (deltaMv >= 50.0f ? "⚠️ " : "✅ ");
        msg += "🔻 <b>Мінімум:</b> C" + String(telem.min_cell_idx) + " (<code>" + String(telem.min_cell_v, 3) + " V</code>)\n";
        msg += "🔺 <b>Максимум:</b> C" + String(telem.max_cell_idx) + " (<code>" + String(telem.max_cell_v, 3) + " V</code>)\n";
        msg += "⚡ <b>Дисбаланс ΔV:</b> " + deltaIcon + "<code>" + String(deltaMv, 0) + " mV</code>\n";
        return msg;
    }

    String buildCellsKeyboard() {
        return "{\"inline_keyboard\":["
               "[{\"text\":\"🔄 Оновити комірки\",\"callback_data\":\"cells_refresh\"},"
               "{\"text\":\"📊 Статус АКБ\",\"callback_data\":\"status_refresh\"}],"
               "[{\"text\":\"⚡ Керування ключами\",\"callback_data\":\"show_control\"}]"
               "]}";
    }

    String buildControlMessage() {
        if (!m_bleClient) return "⚠️ Клієнт BMS недоступний.";
        BmsTelemetry telem = m_bleClient->getTelemetry();

        String msg = "⚡ <b>Керування силовими ключами BMS</b>\n\n";
        msg += "• Зарядний ключ (CHG MOS): " + String(telem.switch_charging ? "🟢 УВІМКНЕНО" : "🔴 ВИМКНЕНО") + "\n";
        msg += "• Розрядний ключ (DSG MOS): " + String(telem.switch_discharging ? "🟢 УВІМКНЕНО" : "🔴 ВИМКНЕНО") + "\n";
        msg += "• Функція балансира: " + String(telem.switch_balancer ? "🟢 УВІМКНЕНО" : "⚪ ВИМКНЕНО") + "\n\n";
        msg += "⚠️ <i>Оберіть дію нижче. Для безпеки кожна дія вимагає обов'язкового підтвердження!</i>";
        return msg;
    }

    String buildControlKeyboard() {
        if (!m_bleClient) return "{\"inline_keyboard\":[]}";
        BmsTelemetry telem = m_bleClient->getTelemetry();

        String chgBtn = telem.switch_charging ?
            "{\"text\":\"🔴 Вимкнути заряд\",\"callback_data\":\"req_chg_off\"}" :
            "{\"text\":\"🟢 Увімкнути заряд\",\"callback_data\":\"req_chg_on\"}";

        String dsgBtn = telem.switch_discharging ?
            "{\"text\":\"🔴 Вимкнути розряд\",\"callback_data\":\"req_dis_off\"}" :
            "{\"text\":\"🟢 Увімкнути розряд\",\"callback_data\":\"req_dis_on\"}";

        String balBtn = telem.switch_balancer ?
            "{\"text\":\"⚪ Вимкнути балансир\",\"callback_data\":\"req_bal_off\"}" :
            "{\"text\":\"🟢 Увімкнути балансир\",\"callback_data\":\"req_bal_on\"}";

        return "{\"inline_keyboard\":["
               "[" + chgBtn + "],"
               "[" + dsgBtn + "],"
               "[" + balBtn + "],"
               "[{\"text\":\"🔄 Оновити\",\"callback_data\":\"control_refresh\"},"
               "{\"text\":\"📊 Назад до статусу\",\"callback_data\":\"status_refresh\"}]"
               "]}";
    }

    String buildConfirmKeyboard(const String& confirmCallback) {
        return "{\"inline_keyboard\":["
               "[{\"text\":\"✅ ТАК, ПІДТВЕРДЖУЮ\",\"callback_data\":\"" + confirmCallback + "\"}],"
               "[{\"text\":\"❌ СКАСУВАТИ\",\"callback_data\":\"show_control\"}]"
               "]}";
    }

    String buildInfoMessage() {
        String msg = "ℹ️ <b>Системна інформація " + String(CHIP_NAME) + ":</b>\n\n";
        msg += "• Прошивка: <b>Universal BMS Monitor v1.4.2 (OTA + DiagLog + SOC Alerts)</b>\n";
        msg += "• Причина старту: <code>" + String(DiagLogger::instance().getResetReasonName()) + "</code>\n";
        msg += "• Вільний RAM (Heap): <code>" + String(ESP.getFreeHeap() / 1024) + " KB</code> (мін: <code>" + String(ESP.getMinFreeHeap() / 1024) + " KB</code>)\n";
        msg += "• Вільний OTA-розділ: <code>" + String(ESP.getFreeSketchSpace() / 1024) + " KB</code>\n";
        msg += "• Wi-Fi RSSI: <code>" + String(WiFi.RSSI()) + " dBm</code>\n";
        msg += "• IP адреса: <code>" + WiFi.localIP().toString() + "</code>\n";
        msg += "• Час роботи (Uptime): <code>" + String(millis() / 60000) + " хв</code>\n";
        if (m_bleClient) {
            BmsTelemetry telem = m_bleClient->getTelemetry();
            msg += "• BLE статус: " + String(telem.connected ? "🟢 З'єднано" : "🔴 Пошук BMS...") +
                   " (RSSI: <code>" + String(m_bleClient->getBleRssi()) + " dBm</code>)\n";
            msg += "• BLE статистика: пакетів <code>" + String(m_bleClient->getRxOkCount()) +
                   "</code> | CRC err: <code>" + String(m_bleClient->getRxCrcErrCount()) +
                   "</code> | реконектів: <code>" + String(m_bleClient->getReconnectCount()) + "</code>\n";
        }
        size_t logSz = DiagLogger::instance().getLogSize();
        msg += "• Діагностичний лог: " + String(DiagLogger::instance().isRecording() ? "🔴 Запис триває" : "⚪ Зупинено") +
               " (<code>" + String(logSz / 1024.0f, 1) + " KB</code>)\n";
        return msg;
    }

    String buildAlertsMessage() {
        String msg = "🔔 <b>Налаштування сповіщень по заряду (SOC)</b>\n\n";
        msg += "• 🔋 <b>Заряджена (≥" + String(m_config.soc_notify_high_pct) + "%):</b> " +
               String(m_config.soc_notify_high_en ? "🟢 УВІМК" : "⚪ ВИМК") + "\n";
        msg += "• ⚠️ <b>Половина (≤" + String(m_config.soc_notify_mid_pct) + "%):</b> " +
               String(m_config.soc_notify_mid_en ? "🟢 УВІМК" : "⚪ ВИМК") + "\n";
        msg += "• 🚨 <b>Аларм (≤" + String(m_config.soc_notify_low_pct) + "%):</b> " +
               String(m_config.soc_notify_low_en ? "🟢 УВІМК" : "⚪ ВИМК") + "\n\n";
        msg += "• 🛡️ <b>Аварійні алерти (ΔV, перегрів, BLE):</b> " +
               String(m_config.alerts_enabled ? "🟢 УВІМК" : "⚪ ВИМК") + "\n\n";
        msg += "💡 <i>Натискайте кнопки нижче для вмикання/вимикання. Щоб змінити пороги %, надішліть:</i>\n"
               "<code>/alerts 90 50 20</code>";
        return msg;
    }

    String buildAlertsKeyboard() {
        String hiTxt = String(m_config.soc_notify_high_en ? "🟢 " : "⚪ ") + "Заряджена ≥" + String(m_config.soc_notify_high_pct) + "%";
        String mdTxt = String(m_config.soc_notify_mid_en  ? "🟢 " : "⚪ ") + "Половина ≤" + String(m_config.soc_notify_mid_pct) + "%";
        String loTxt = String(m_config.soc_notify_low_en  ? "🟢 " : "⚪ ") + "Аларм ≤" + String(m_config.soc_notify_low_pct) + "%";
        String alTxt = String(m_config.alerts_enabled     ? "🟢 " : "⚪ ") + "Аварійні алерти";
        return "{\"inline_keyboard\":["
               "[{\"text\":\"" + hiTxt + "\",\"callback_data\":\"tg_toggle_soc_hi\"}],"
               "[{\"text\":\"" + mdTxt + "\",\"callback_data\":\"tg_toggle_soc_md\"}],"
               "[{\"text\":\"" + loTxt + "\",\"callback_data\":\"tg_toggle_soc_lo\"}],"
               "[{\"text\":\"" + alTxt + "\",\"callback_data\":\"tg_toggle_alerts\"}],"
               "[{\"text\":\"📊 Назад до статусу\",\"callback_data\":\"status_refresh\"}]"
               "]}";
    }

    String buildLogMenuMessage() {
        DiagLogger& dl = DiagLogger::instance();
        String msg = "📋 <b>Діагностичний лог (SPIFFS)</b>\n\n";
        msg += "• Стан: " + String(dl.isRecording() ? "🔴 <b>Йде запис</b>" : "⚪ Зупинено") + "\n";
        if (dl.isRecording()) {
            uint32_t rem = dl.getRemainingSec();
            msg += "• Залишилось: <code>" + String(rem / 60) + " хв " + String(rem % 60) + " с</code>\n";
        }
        msg += "• Розмір файлу: <code>" + String(dl.getLogSize() / 1024.0f, 1) + " KB</code> (ліміт 48 KB)\n";
        msg += "• Останній ребут: <code>" + String(dl.getResetReasonName()) + "</code>\n\n";
        msg += "💡 <i>Після завершення таймера бот автоматично надішле файл <code>.txt</code> у цей чат. Логи зберігаються у SPIFFS і не зникають навіть після перезавантаження.</i>";
        return msg;
    }

    String buildLogMenuKeyboard() {
        return "{\"inline_keyboard\":["
               "[{\"text\":\"▶️ 10 хв\",\"callback_data\":\"log_start_10\"},"
               "{\"text\":\"▶️ 15 хв\",\"callback_data\":\"log_start_15\"},"
               "{\"text\":\"▶️ 20 хв\",\"callback_data\":\"log_start_20\"}],"
               "[{\"text\":\"📤 Надіслати файл зараз\",\"callback_data\":\"log_send\"}],"
               "[{\"text\":\"⏹️ Зупинити\",\"callback_data\":\"log_stop\"},"
               "{\"text\":\"🗑️ Очистити\",\"callback_data\":\"log_clear\"}],"
               "[{\"text\":\"🔄 Оновити\",\"callback_data\":\"log_refresh\"},"
               "{\"text\":\"📊 Статус\",\"callback_data\":\"status_refresh\"}]"
               "]}";
    }

    String buildOtaMenuMessage() {
        String msg = "🔄 <b>OTA оновлення прошивки через Telegram</b>\n\n";
        msg += "• Платформа: <code>" + String(CHIP_NAME) + "</code>\n";
        msg += "• Поточна версія: <b>v1.4.2</b>\n";
        msg += "• Доступно для OTA: <code>" + String(ESP.getFreeSketchSpace() / 1024) + " KB</code>\n\n";
        msg += "<b>Способи оновлення:</b>\n";
        msg += "1️⃣ Надішліть файл <code>*_app.bin</code> документом прямо в цей чат.\n";
        msg += "2️⃣ Натисніть кнопку нижче для оновлення з GitHub (<code>main</code>).\n";
        msg += "3️⃣ Або надішліть <code>/ota https://.../_app.bin</code>.\n\n";
        msg += "🛡️ <i>Автоперевірка заголовка ESP, чіпа (" + String(CHIP_NAME) + ") та захист від випадкового _factory.bin.</i>";
        return msg;
    }

    String buildOtaMenuKeyboard() {
        if (strlen(GITHUB_OTA_URL) > 0) {
            return "{\"inline_keyboard\":["
                   "[{\"text\":\"☁️ Оновити з GitHub (main)\",\"callback_data\":\"req_ota_github\"}],"
                   "[{\"text\":\"📊 Статус АКБ\",\"callback_data\":\"status_refresh\"}]"
                   "]}";
        }
        return "{\"inline_keyboard\":[[{\"text\":\"📊 Статус АКБ\",\"callback_data\":\"status_refresh\"}]]}";
    }

    String buildOtaConfirmKeyboard() {
        return "{\"inline_keyboard\":["
               "[{\"text\":\"✅ ТАК, ОНОВИТИ ПРОШИВКУ\",\"callback_data\":\"cf_ota_start\"}],"
               "[{\"text\":\"❌ СКАСУВАТИ\",\"callback_data\":\"cf_ota_cancel\"}]"
               "]}";
    }

    // Acknowledge processed updates before rebooting so Telegram won't replay the OTA trigger
    void ackLatestUpdate() {
        if (m_lastUpdateId <= 0) return;
        String urlParams = "getUpdates?offset=" + String(m_lastUpdateId + 1) + "&limit=1&timeout=0";
        sendApiRequest(urlParams, "{}");
    }

    bool resolveTelegramFileUrl(const String& fileId, String& outUrl, String& outErr) {
        JsonDocument reqDoc;
        reqDoc["file_id"] = fileId;
        String payload;
        serializeJson(reqDoc, payload);

        String resp = sendApiRequest("getFile", payload);
        if (resp.length() == 0) {
            outErr = "Порожня відповідь від Telegram getFile API.";
            return false;
        }
        JsonDocument resDoc;
        DeserializationError err = deserializeJson(resDoc, resp);
        if (err || !resDoc["ok"].as<bool>()) {
            String desc = resDoc["description"].as<String>();
            outErr = desc.length() > 0 ? ("Telegram getFile: " + desc) : "Не вдалося отримати шлях до файлу в Telegram.";
            return false;
        }
        String filePath = resDoc["result"]["file_path"].as<String>();
        if (filePath.length() == 0) {
            outErr = "Telegram не повернув file_path.";
            return false;
        }
        outUrl = "https://api.telegram.org/file/bot" + m_config.bot_token + "/" + filePath;
        return true;
    }

    void handleIncomingDocument(int64_t chatId, JsonObject docObj) {
        if (!isAuthorized(chatId)) {
            sendMessage(chatId, "⛔ <b>Доступ заборонено!</b> OTA доступне лише авторизованим адміністраторам.");
            return;
        }

        String fileName = docObj["file_name"].as<String>();
        String fileId = docObj["file_id"].as<String>();
        size_t fileSize = docObj["file_size"].as<size_t>();
        String lowerName = fileName;
        lowerName.toLowerCase();

        if (!lowerName.endsWith(".bin")) {
            sendMessage(chatId, "ℹ️ Для OTA оновлення надішліть бінарний файл прошивки з розширенням <code>.bin</code> (наприклад, <code>esp32c6_universal_bms_monitor_app.bin</code>).");
            return;
        }

        if (lowerName.indexOf("factory") >= 0) {
            sendMessage(chatId, "❌ <b>Відхилено:</b> файл <code>" + fileName + "</code> схожий на <code>factory.bin</code> (для USB-прошивки з адреси 0x0000).\n\nДля OTA надішліть <code>*_app.bin</code>!");
            return;
        }

        size_t maxSpace = ESP.getFreeSketchSpace();
        if (fileSize < 100000) {
            sendMessage(chatId, "❌ Файл занадто малий (" + String(fileSize) + " байт) — не схожий на прошивку ESP32.");
            return;
        }
        if (maxSpace > 0 && fileSize > maxSpace) {
            sendMessage(chatId, "❌ Файл (" + String(fileSize / 1024) + " KB) не поміститься в OTA-розділ (" + String(maxSpace / 1024) + " KB).");
            return;
        }

        m_pendingOtaType = OTA_TG_FILE;
        m_pendingOtaRef = fileId;
        m_pendingOtaName = fileName;
        m_pendingOtaSize = fileSize;
        m_pendingOtaChatId = chatId;
        m_pendingOtaTime = millis();

        String prompt = "📦 <b>Підтвердження OTA оновлення</b>\n\n";
        prompt += "• Файл: <code>" + fileName + "</code>\n";
        prompt += "• Розмір: <code>" + String(fileSize / 1024.0f, 1) + " KB</code>\n";
        prompt += "• Платформа: <code>" + String(CHIP_NAME) + "</code>\n\n";
        prompt += "⚠️ <i>Під час оновлення BLE буде тимчасово призупинено, а після запису плата перезавантажиться.</i>";
        sendMessage(chatId, prompt, buildOtaConfirmKeyboard());
    }

    void performTelegramOta(int64_t chatId, int32_t msgId) {
        PendingOtaType otaType = m_pendingOtaType;
        String otaRef = m_pendingOtaRef;
        String otaName = m_pendingOtaName;
        clearPendingOta();

        // Acknowledge update offset immediately so reboot will never re-trigger OTA
        ackLatestUpdate();

        String downloadUrl = "";
        if (otaType == OTA_TG_FILE) {
            String resolveErr;
            if (!resolveTelegramFileUrl(otaRef, downloadUrl, resolveErr)) {
                editMessageText(chatId, msgId, "❌ <b>Помилка OTA:</b> " + resolveErr);
                return;
            }
        } else if (otaType == OTA_URL) {
            downloadUrl = otaRef;
        } else {
            editMessageText(chatId, msgId, "❌ Немає активного запиту OTA.");
            return;
        }

        editMessageText(chatId, msgId,
                        "⏳ <b>OTA оновлення розпочато...</b>\n\n"
                        "• Файл: <code>" + otaName + "</code>\n"
                        "• Крок 1/2: Пауза BLE та завантаження прошивки...\n"
                        "<i>Не вимикайте живлення " + String(CHIP_NAME) + "!</i>");

        if (m_bleClient) {
            m_bleClient->setOtaPaused(true);
            vTaskDelay(pdMS_TO_TICKS(350));
        }
        if (DiagLogger::instance().isRecording()) {
            DiagLogger::instance().stopRecording();
        }

        String errMsg = "";
        bool success = false;
        size_t totalWritten = 0;

        WiFiClientSecure client;
        client.setInsecure();
        client.setTimeout(20000);

        HTTPClient http;
        http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
        http.setTimeout(20000);

        if (!http.begin(client, downloadUrl)) {
            errMsg = "Не вдалося ініціалізувати HTTPS-з'єднання.";
        } else {
            int httpCode = http.GET();
            if (httpCode != HTTP_CODE_OK) {
                errMsg = "HTTP помилка завантаження: " + String(httpCode) + " (" + http.errorToString(httpCode) + ")";
            } else {
                int contentLen = http.getSize();
                size_t maxSpace = ESP.getFreeSketchSpace();

                if (contentLen > 0 && contentLen < 100000) {
                    errMsg = "Файл занадто малий (" + String(contentLen) + " байт).";
                } else if (contentLen > 0 && maxSpace > 0 && (size_t)contentLen > maxSpace) {
                    errMsg = "Прошивка (" + String(contentLen / 1024) + " KB) більша за OTA-розділ (" + String(maxSpace / 1024) + " KB).";
                } else {
                    WiFiClient* stream = http.getStreamPtr();
                    uint8_t* buf = new (std::nothrow) uint8_t[2048];
                    if (!buf) {
                        errMsg = "Недостатньо вільної пам'яті RAM для буфера OTA.";
                    } else {
                        uint8_t headerBuf[64];
                        size_t headerGot = 0;
                        bool updateStarted = false;
                        uint32_t lastDataMs = millis();

                        while ((http.connected() || stream->available() > 0) && (contentLen <= 0 || totalWritten < (size_t)contentLen)) {
                            size_t avail = stream->available();
                            if (avail == 0) {
                                if (millis() - lastDataMs > 15000) {
                                    errMsg = "Таймаут очікування даних під час завантаження.";
                                    break;
                                }
                                vTaskDelay(pdMS_TO_TICKS(5));
                                continue;
                            }

                            size_t toRead = avail > 2048 ? 2048 : avail;
                            int bytesRead = stream->readBytes(buf, toRead);
                            if (bytesRead <= 0) {
                                vTaskDelay(pdMS_TO_TICKS(5));
                                continue;
                            }
                            lastDataMs = millis();

                            const uint8_t* writePtr = buf;
                            size_t writeLen = (size_t)bytesRead;

                            // Buffer first 36 bytes to verify ESP32 app image header before erasing flash
                            if (!updateStarted) {
                                size_t need = 36 - headerGot;
                                size_t copyLen = writeLen < need ? writeLen : need;
                                memcpy(headerBuf + headerGot, writePtr, copyLen);
                                headerGot += copyLen;
                                writePtr += copyLen;
                                writeLen -= copyLen;

                                if (headerGot < 36) {
                                    continue;
                                }

                                // 1. ESP image magic byte (0xE9)
                                if (headerBuf[0] != 0xE9) {
                                    errMsg = "Невалідний заголовок файлу (очікується ESP image 0xE9, отримано 0x" + String(headerBuf[0], HEX) + ").";
                                    break;
                                }

                                // 2. esp_app_desc_t magic word at offset 32 (0xABCD5432) -> rejects factory.bin!
                                uint32_t appDescMagic = ((uint32_t)headerBuf[32]) |
                                                        ((uint32_t)headerBuf[33] << 8) |
                                                        ((uint32_t)headerBuf[34] << 16) |
                                                        ((uint32_t)headerBuf[35] << 24);
                                if (appDescMagic != 0xABCD5432UL) {
                                    errMsg = "Файл не є OTA app-образом (можливо це factory.bin). Використовуйте *_app.bin!";
                                    break;
                                }

                                // 3. Chip ID at offset 12 (0x000D = ESP32-C6, 0x0009 = ESP32-S3)
                                uint16_t fileChipId = ((uint16_t)headerBuf[12]) | ((uint16_t)headerBuf[13] << 8);
                                if (EXPECTED_CHIP_ID != 0 && fileChipId != EXPECTED_CHIP_ID) {
                                    String gotChip = (fileChipId == 0x000D) ? "ESP32-C6" : ((fileChipId == 0x0009) ? "ESP32-S3" : ("0x" + String(fileChipId, HEX)));
                                    errMsg = "Невідповідна платформа прошивки! Файл зібрано для " + gotChip + ", а цей пристрій — " + String(CHIP_NAME) + ".";
                                    break;
                                }

                                if (!Update.begin(contentLen > 0 ? (size_t)contentLen : UPDATE_SIZE_UNKNOWN, U_FLASH)) {
                                    errMsg = "Update.begin() помилка: " + String(Update.errorString());
                                    break;
                                }
                                updateStarted = true;

                                if (Update.write(headerBuf, headerGot) != headerGot) {
                                    errMsg = "Помилка запису заголовка у flash: " + String(Update.errorString());
                                    break;
                                }
                                totalWritten += headerGot;
                            }

                            if (writeLen > 0) {
                                size_t written = Update.write(const_cast<uint8_t*>(writePtr), writeLen);
                                if (written != writeLen) {
                                    errMsg = "Помилка запису у flash: " + String(Update.errorString());
                                    break;
                                }
                                totalWritten += written;
                            }
                            vTaskDelay(1);
                        }

                        delete[] buf;

                        if (errMsg.length() == 0) {
                            if (!updateStarted) {
                                errMsg = "Завантажено замало даних (" + String(headerGot) + " байт).";
                            } else if (contentLen > 0 && totalWritten != (size_t)contentLen) {
                                errMsg = "Завантаження перервано: отримано " + String(totalWritten) + " з " + String(contentLen) + " байт.";
                            } else if (!Update.end(true)) {
                                errMsg = "Update.end() помилка: " + String(Update.errorString());
                            } else {
                                success = true;
                            }
                        }

                        if (!success && updateStarted) {
                            Update.abort();
                        }
                    }
                }
            }
            http.end();
        }

        if (success) {
            Serial.printf("[OTA] Telegram OTA SUCCESS (%u bytes). Rebooting...\n", (unsigned int)totalWritten);
            editMessageText(chatId, msgId,
                            "✅ <b>OTA оновлення успішно завершено!</b>\n\n"
                            "• Файл: <code>" + otaName + "</code>\n"
                            "• Записано: <code>" + String(totalWritten / 1024.0f, 1) + " KB</code>\n"
                            "🔄 <i>Перезавантаження " + String(CHIP_NAME) + "...</i>");
            vTaskDelay(pdMS_TO_TICKS(1200));
            ESP.restart();
        } else {
            Serial.printf("[OTA] Telegram OTA FAILED: %s\n", errMsg.c_str());
            if (m_bleClient) {
                m_bleClient->setOtaPaused(false);
            }
            editMessageText(chatId, msgId,
                            "❌ <b>OTA оновлення не вдалося!</b>\n\n"
                            "• Причина: <code>" + errMsg + "</code>\n"
                            "• Записано: <code>" + String(totalWritten / 1024.0f, 1) + " KB</code>\n"
                            "ℹ️ <i>Попередня прошивка не пошкоджена, BLE роботу відновлено.</i>");
        }
    }

    // Process polling updates from Telegram
    void pollUpdates() {
        String urlParams = "getUpdates?offset=" + String(m_lastUpdateId + 1) + "&limit=3&timeout=0";
        String resp = sendApiRequest(urlParams, "{}");
        if (resp.length() == 0) return;

        JsonDocument doc;
        DeserializationError err = deserializeJson(doc, resp);
        if (err || !doc["ok"].as<bool>()) return;

        JsonArray results = doc["result"].as<JsonArray>();
        for (JsonObject update : results) {
            int32_t updateId = update["update_id"].as<int32_t>();
            if (updateId >= m_lastUpdateId) {
                m_lastUpdateId = updateId;
            }

            // Normal text message or document (.bin firmware for OTA)
            if (update["message"].is<JsonObject>()) {
                JsonObject msg = update["message"].as<JsonObject>();
                int64_t chatId = msg["chat"]["id"].as<int64_t>();
                if (msg["document"].is<JsonObject>()) {
                    handleIncomingDocument(chatId, msg["document"].as<JsonObject>());
                } else if (!msg["text"].isNull()) {
                    String text = msg["text"].as<String>();
                    handleIncomingMessage(chatId, text);
                }
            }
            // Inline button callback query
            else if (update["callback_query"].is<JsonObject>()) {
                JsonObject cb = update["callback_query"].as<JsonObject>();
                String queryId = cb["id"].as<String>();
                String data = cb["data"].as<String>();
                int64_t chatId = cb["message"]["chat"]["id"].as<int64_t>();
                int32_t msgId = cb["message"]["message_id"].as<int32_t>();
                handleCallbackQuery(queryId, chatId, msgId, data);
            }
        }
    }

    void handleIncomingMessage(int64_t chatId, String text) {
        text.trim();
        Serial.printf("[Telegram] Message from Chat ID %lld: '%s'\n", (long long)chatId, text.c_str());

        // Authorization check
        if (!isAuthorized(chatId)) {
            Serial.printf("[Telegram] Unauthorized access attempt from Chat ID: %lld\n", (long long)chatId);
            String denied = "⛔ <b>Доступ заборонено!</b>\n\n"
                            "Ваш User ID: <code>" + String(chatId) + "</code>\n"
                            "Цей ID не внесений до списку дозволених адміністраторів у налаштуваннях ESP32-C6.\n"
                            "Для надання доступу додайте цей ID через Web Dashboard: http://bms-monitor.local/setup";
            sendMessage(chatId, denied);
            return;
        }
        m_lastUserActivityMs = millis();

        // Handle slash commands
        if (text == "/start" || text == "/help") {
            String welcome = "👋 <b>Вітаю в Universal BMS Monitor!</b>\n\n"
                             "Пристрій на базі <b>" + String(CHIP_NAME) + "</b> здійснює моніторинг та віддалену діагностику вашої Smart BMS через Bluetooth LE.\n\n"
                             "<b>Доступні команди:</b>\n"
                             "📊 /status — Поточний стан АКБ, напруга, струм, потужність, SOC, температури\n"
                             "🔋 /cells — Детальна таблиця напруг по кожній комірці та точний дисбаланс ΔV\n"
                             "⚡ /control — Безпечне керування ключами заряду, розряду та балансиром\n"
                             "🔔 /alerts — Налаштування сповіщень по % заряду (90% / 50% / 20%)\n"
                             "📋 /log — Запис діагностичних логів у SPIFFS (10/15/20 хв) та відправка файлом\n"
                             "🔄 /ota — Оновлення прошивки по повітрю (надішліть *_app.bin або з GitHub)\n"
                             "ℹ️ /info — Системна інформація " + String(CHIP_NAME) + " (Wi-Fi, Heap, Uptime, BLE)\n\n"
                             "💡 <i>Ви також можете користуватися зручними інлайн-кнопками під повідомленнями.</i>";
            sendMessage(chatId, welcome, buildStatusKeyboard());
        }
        else if (text == "/status") {
            sendMessage(chatId, buildStatusMessage(), buildStatusKeyboard());
        }
        else if (text == "/cells") {
            sendMessage(chatId, buildCellsMessage(), buildCellsKeyboard());
        }
        else if (text == "/control") {
            sendMessage(chatId, buildControlMessage(), buildControlKeyboard());
        }
        else if (text == "/alerts") {
            sendMessage(chatId, buildAlertsMessage(), buildAlertsKeyboard());
        }
        else if (text.startsWith("/alerts ")) {
            int hi = 0, md = 0, lo = 0;
            if (sscanf(text.c_str() + 8, "%d %d %d", &hi, &md, &lo) == 3) {
                m_config.soc_notify_high_pct = constrain(hi, 50, 100);
                m_config.soc_notify_mid_pct  = constrain(md, 10, 95);
                m_config.soc_notify_low_pct  = constrain(lo, 5, 80);
                ConfigManager::saveTelegram(m_config);
                m_socTrackerInitialized = false;
                sendMessage(chatId, "✅ Пороги SOC оновлено!\n\n" + buildAlertsMessage(), buildAlertsKeyboard());
            } else {
                sendMessage(chatId, "❌ Формат: <code>/alerts 90 50 20</code> (заряджена, половина, аларм).");
            }
        }
        else if (text == "/ota") {
            sendMessage(chatId, buildOtaMenuMessage(), buildOtaMenuKeyboard());
        }
        else if (text.startsWith("/ota ")) {
            String url = text.substring(5);
            url.trim();
            if (!url.startsWith("https://")) {
                sendMessage(chatId, "❌ URL для OTA має починатися з <code>https://</code>.");
                return;
            }
            if (url.indexOf("factory") >= 0) {
                sendMessage(chatId, "❌ Схоже на <code>factory.bin</code>. Для OTA вкажіть посилання на <code>*_app.bin</code>.");
                return;
            }
            int slashIdx = url.lastIndexOf('/');
            String dispName = (slashIdx >= 0 && slashIdx + 1 < (int)url.length()) ? url.substring(slashIdx + 1) : "firmware.bin";
            m_pendingOtaType = OTA_URL;
            m_pendingOtaRef = url;
            m_pendingOtaName = dispName;
            m_pendingOtaSize = 0;
            m_pendingOtaChatId = chatId;
            m_pendingOtaTime = millis();

            String prompt = "📦 <b>Підтвердження OTA за посиланням</b>\n\n";
            prompt += "• Файл: <code>" + dispName + "</code>\n";
            prompt += "• Джерело: <code>" + url + "</code>\n";
            prompt += "• Платформа: <code>" + String(CHIP_NAME) + "</code>\n\n";
            prompt += "⚠️ <i>Підтвердити завантаження та перепрошивку?</i>";
            sendMessage(chatId, prompt, buildOtaConfirmKeyboard());
        }
        else if (text == "/log") {
            sendMessage(chatId, buildLogMenuMessage(), buildLogMenuKeyboard());
        }
        else if (text.startsWith("/log ")) {
            String arg = text.substring(5);
            arg.trim();
            if (arg == "stop") {
                DiagLogger::instance().stopRecording();
                sendMessage(chatId, "⏹️ Запис діагностичного логу зупинено.\n" + buildLogMenuMessage(), buildLogMenuKeyboard());
            } else if (arg == "get" || arg == "send") {
                if (!DiagLogger::instance().hasLogFile() || DiagLogger::instance().getLogSize() == 0) {
                    sendMessage(chatId, "ℹ️ Файл логів порожній. Запустіть запис командою /log.");
                } else {
                    String fname = "bms_diag_" + String(millis() / 1000) + "s.txt";
                    String cap = "📋 Діагностичний лог (" + String(DiagLogger::instance().getLogSize() / 1024.0f, 1) + " KB)";
                    if (!sendLogDocument(chatId, fname, cap)) {
                        sendMessage(chatId, "❌ Помилка надсилання файлу логів у Telegram.");
                    }
                }
            } else {
                int mins = arg.toInt();
                if (mins < 1 || mins > 60) mins = 15;
                if (DiagLogger::instance().startRecording((uint32_t)mins, chatId)) {
                    m_lastDiagSnapshotMs = 0;
                    logHealthSnapshot();
                    sendMessage(chatId, "🔴 <b>Запис логів запущено на " + String(mins) + " хв!</b>\nПісля завершення файл <code>.txt</code> надійде автоматично.", buildLogMenuKeyboard());
                } else {
                    sendMessage(chatId, "❌ Не вдалося запустити запис у SPIFFS.");
                }
            }
        }
        else if (text == "/info") {
            sendMessage(chatId, buildInfoMessage());
        }
        else {
            sendMessage(chatId, "❓ Невідома команда. Натисніть /status, /cells, /control, /log, /ota або /info.");
        }
    }

    void handleCallbackQuery(const String& queryId, int64_t chatId, int32_t msgId, const String& data) {
        Serial.printf("[Telegram] CallbackQuery from Chat ID %lld: '%s'\n", (long long)chatId, data.c_str());

        if (!isAuthorized(chatId)) {
            answerCallbackQuery(queryId, "⛔ Доступ заборонено!", true);
            return;
        }
        m_lastUserActivityMs = millis();

        // Navigation & Refresh callbacks
        if (data == "status_refresh") {
            answerCallbackQuery(queryId, "🔄 Оновлення...");
            editMessageText(chatId, msgId, buildStatusMessage(), buildStatusKeyboard());
        }
        else if (data == "show_cells" || data == "cells_refresh") {
            answerCallbackQuery(queryId, "🔋 Оновлення комірок...");
            editMessageText(chatId, msgId, buildCellsMessage(), buildCellsKeyboard());
        }
        else if (data == "show_control" || data == "control_refresh") {
            answerCallbackQuery(queryId, "⚡ Панель керування");
            editMessageText(chatId, msgId, buildControlMessage(), buildControlKeyboard());
        }
        else if (data == "show_alerts") {
            answerCallbackQuery(queryId, "🔔 Сповіщення SOC");
            editMessageText(chatId, msgId, buildAlertsMessage(), buildAlertsKeyboard());
        }
        else if (data == "tg_toggle_soc_hi") {
            m_config.soc_notify_high_en = !m_config.soc_notify_high_en;
            ConfigManager::saveTelegram(m_config);
            m_socTrackerInitialized = false;
            answerCallbackQuery(queryId, m_config.soc_notify_high_en ? "🟢 Увімкнено" : "⚪ Вимкнено");
            editMessageText(chatId, msgId, buildAlertsMessage(), buildAlertsKeyboard());
        }
        else if (data == "tg_toggle_soc_md") {
            m_config.soc_notify_mid_en = !m_config.soc_notify_mid_en;
            ConfigManager::saveTelegram(m_config);
            m_socTrackerInitialized = false;
            answerCallbackQuery(queryId, m_config.soc_notify_mid_en ? "🟢 Увімкнено" : "⚪ Вимкнено");
            editMessageText(chatId, msgId, buildAlertsMessage(), buildAlertsKeyboard());
        }
        else if (data == "tg_toggle_soc_lo") {
            m_config.soc_notify_low_en = !m_config.soc_notify_low_en;
            ConfigManager::saveTelegram(m_config);
            m_socTrackerInitialized = false;
            answerCallbackQuery(queryId, m_config.soc_notify_low_en ? "🟢 Увімкнено" : "⚪ Вимкнено");
            editMessageText(chatId, msgId, buildAlertsMessage(), buildAlertsKeyboard());
        }
        else if (data == "tg_toggle_alerts") {
            m_config.alerts_enabled = !m_config.alerts_enabled;
            ConfigManager::saveTelegram(m_config);
            answerCallbackQuery(queryId, m_config.alerts_enabled ? "🟢 Аварійні алерти УВІМК" : "⚪ Аварійні алерти ВИМК");
            editMessageText(chatId, msgId, buildAlertsMessage(), buildAlertsKeyboard());
        }

        // Switch Request Confirmation Prompts (Requirement 1)
        else if (data == "req_chg_off") {
            answerCallbackQuery(queryId);
            String prompt = "⚠️ <b>ПІДТВЕРДЖЕННЯ ДІЇ:</b>\n\nВи дійсно бажаєте <b>ВИМКНУТИ ЗАРЯД</b> АКБ (CHG MOS)?\nЗаряджання від інвертора чи ЗП припиниться.";
            editMessageText(chatId, msgId, prompt, buildConfirmKeyboard("cf_chg_off"));
        }
        else if (data == "req_chg_on") {
            answerCallbackQuery(queryId);
            String prompt = "⚡ <b>ПІДТВЕРДЖЕННЯ ДІЇ:</b>\n\nУвімкнути <b>ЗАРЯД</b> АКБ (CHG MOS)?";
            editMessageText(chatId, msgId, prompt, buildConfirmKeyboard("cf_chg_on"));
        }
        else if (data == "req_dis_off") {
            answerCallbackQuery(queryId);
            String prompt = "🚨 <b>УВАГА! КРИТИЧНЕ ПІДТВЕРДЖЕННЯ:</b>\n\n"
                            "Ви дійсно бажаєте <b>ВИМКНУТИ РОЗРЯД</b> АКБ (DSG MOS)?\n"
                            "Це призведе до <b>миттєвого знеструмлення виходу батареї та інвертора / навантаження</b>!";
            editMessageText(chatId, msgId, prompt, buildConfirmKeyboard("cf_dis_off"));
        }
        else if (data == "req_dis_on") {
            answerCallbackQuery(queryId);
            String prompt = "⚡ <b>ПІДТВЕРДЖЕННЯ ДІЇ:</b>\n\nУвімкнути <b>РОЗРЯД</b> АКБ (DSG MOS)?\nНапруга знову подасться на клеми інвертора.";
            editMessageText(chatId, msgId, prompt, buildConfirmKeyboard("cf_dis_on"));
        }
        else if (data == "req_bal_off") {
            answerCallbackQuery(queryId);
            String prompt = "⚠️ <b>ПІДТВЕРДЖЕННЯ ДІЇ:</b>\n\nВимкнути функцію активного <b>БАЛАНСИРА</b>?";
            editMessageText(chatId, msgId, prompt, buildConfirmKeyboard("cf_bal_off"));
        }
        else if (data == "req_bal_on") {
            answerCallbackQuery(queryId);
            String prompt = "⚡ <b>ПІДТВЕРДЖЕННЯ ДІЇ:</b>\n\nУвімкнути функцію активного <b>БАЛАНСИРА</b>?";
            editMessageText(chatId, msgId, prompt, buildConfirmKeyboard("cf_bal_on"));
        }

        // Execute Confirmed Switch Commands
        else if (data == "cf_chg_off") {
            bool ok = m_bleClient ? m_bleClient->setCharging(false) : false;
            answerCallbackQuery(queryId, ok ? "✅ Заряд вимкнено" : "❌ Помилка надсилання до BMS", true);
            vTaskDelay(pdMS_TO_TICKS(400));
            editMessageText(chatId, msgId, buildControlMessage(), buildControlKeyboard());
        }
        else if (data == "cf_chg_on") {
            bool ok = m_bleClient ? m_bleClient->setCharging(true) : false;
            answerCallbackQuery(queryId, ok ? "✅ Заряд увімкнено" : "❌ Помилка надсилання до BMS", true);
            vTaskDelay(pdMS_TO_TICKS(400));
            editMessageText(chatId, msgId, buildControlMessage(), buildControlKeyboard());
        }
        else if (data == "cf_dis_off") {
            bool ok = m_bleClient ? m_bleClient->setDischarging(false) : false;
            answerCallbackQuery(queryId, ok ? "✅ Розряд ВИМКНЕНО" : "❌ Помилка надсилання до BMS", true);
            vTaskDelay(pdMS_TO_TICKS(400));
            editMessageText(chatId, msgId, buildControlMessage(), buildControlKeyboard());
        }
        else if (data == "cf_dis_on") {
            bool ok = m_bleClient ? m_bleClient->setDischarging(true) : false;
            answerCallbackQuery(queryId, ok ? "✅ Розряд УВІМКНЕНО" : "❌ Помилка надсилання до BMS", true);
            vTaskDelay(pdMS_TO_TICKS(400));
            editMessageText(chatId, msgId, buildControlMessage(), buildControlKeyboard());
        }
        else if (data == "cf_bal_off") {
            bool ok = m_bleClient ? m_bleClient->setBalancer(false) : false;
            answerCallbackQuery(queryId, ok ? "✅ Балансир вимкнено" : "❌ Помилка надсилання до BMS", true);
            vTaskDelay(pdMS_TO_TICKS(400));
            editMessageText(chatId, msgId, buildControlMessage(), buildControlKeyboard());
        }
        else if (data == "cf_bal_on") {
            bool ok = m_bleClient ? m_bleClient->setBalancer(true) : false;
            answerCallbackQuery(queryId, ok ? "✅ Балансир увімкнено" : "❌ Помилка надсилання до BMS", true);
            vTaskDelay(pdMS_TO_TICKS(400));
            editMessageText(chatId, msgId, buildControlMessage(), buildControlKeyboard());
        }

        // Diagnostic Log Callbacks
        else if (data == "log_refresh") {
            answerCallbackQuery(queryId, "🔄 Оновлено");
            editMessageText(chatId, msgId, buildLogMenuMessage(), buildLogMenuKeyboard());
        }
        else if (data == "log_start_10" || data == "log_start_15" || data == "log_start_20") {
            uint32_t mins = (data == "log_start_10") ? 10 : ((data == "log_start_15") ? 15 : 20);
            if (DiagLogger::instance().startRecording(mins, chatId)) {
                m_lastDiagSnapshotMs = 0;
                logHealthSnapshot();
                answerCallbackQuery(queryId, "🔴 Запис запущено на " + String(mins) + " хв");
                editMessageText(chatId, msgId, buildLogMenuMessage(), buildLogMenuKeyboard());
            } else {
                answerCallbackQuery(queryId, "❌ Помилка SPIFFS", true);
            }
        }
        else if (data == "log_stop") {
            DiagLogger::instance().stopRecording();
            answerCallbackQuery(queryId, "⏹️ Запис зупинено");
            editMessageText(chatId, msgId, buildLogMenuMessage(), buildLogMenuKeyboard());
        }
        else if (data == "log_clear") {
            DiagLogger::instance().stopRecording();
            DiagLogger::instance().clearLogFile();
            answerCallbackQuery(queryId, "🗑️ Лог очищено");
            editMessageText(chatId, msgId, buildLogMenuMessage(), buildLogMenuKeyboard());
        }
        else if (data == "log_send") {
            if (!DiagLogger::instance().hasLogFile() || DiagLogger::instance().getLogSize() == 0) {
                answerCallbackQuery(queryId, "ℹ️ Файл логів порожній", true);
            } else {
                answerCallbackQuery(queryId, "📤 Надсилання файлу...");
                String fname = "bms_diag_" + String(millis() / 1000) + "s.txt";
                String cap = "📋 Діагностичний лог (" + String(DiagLogger::instance().getLogSize() / 1024.0f, 1) + " KB)";
                if (!sendLogDocument(chatId, fname, cap)) {
                    sendMessage(chatId, "❌ Не вдалося надіслати файл логів.");
                }
            }
        }

        // Telegram OTA Callbacks
        else if (data == "req_ota_github") {
            if (strlen(GITHUB_OTA_URL) == 0) {
                answerCallbackQuery(queryId, "❌ GitHub OTA URL не налаштовано для цієї платформи", true);
                return;
            }
            answerCallbackQuery(queryId);
            String url = String(GITHUB_OTA_URL);
            int slashIdx = url.lastIndexOf('/');
            String dispName = (slashIdx >= 0) ? url.substring(slashIdx + 1) : "firmware_app.bin";

            m_pendingOtaType = OTA_URL;
            m_pendingOtaRef = url;
            m_pendingOtaName = dispName;
            m_pendingOtaSize = 0;
            m_pendingOtaChatId = chatId;
            m_pendingOtaTime = millis();

            String prompt = "☁️ <b>Підтвердження OTA з GitHub (main)</b>\n\n";
            prompt += "• Файл: <code>" + dispName + "</code>\n";
            prompt += "• Платформа: <code>" + String(CHIP_NAME) + "</code>\n\n";
            prompt += "⚠️ <i>Завантажити актуальну прошивку з GitHub та оновити пристрій?</i>";
            editMessageText(chatId, msgId, prompt, buildOtaConfirmKeyboard());
        }
        else if (data == "cf_ota_cancel") {
            clearPendingOta();
            answerCallbackQuery(queryId, "Скасовано");
            editMessageText(chatId, msgId, "❌ OTA оновлення скасовано.", buildOtaMenuKeyboard());
        }
        else if (data == "cf_ota_start") {
            if (m_pendingOtaType == OTA_NONE || m_pendingOtaChatId != chatId || (millis() - m_pendingOtaTime > OTA_CONFIRM_TIMEOUT_MS)) {
                clearPendingOta();
                answerCallbackQuery(queryId, "⌛ Час підтвердження вийшов, повторіть запит", true);
                editMessageText(chatId, msgId, "⌛ Час підтвердження OTA вичерпано. Надішліть файл ще раз або викличте /ota.");
                return;
            }
            answerCallbackQuery(queryId, "🚀 Запуск OTA оновлення...");
            performTelegramOta(chatId, msgId);
        }
    }

    // Proactive Push Alert Monitoring (Requirement 2)
    void checkAlerts() {
        if (!m_bleClient) return;
        BmsTelemetry telem = m_bleClient->getTelemetry();
        uint32_t now = millis();

        // 1. Connection Tracking
        if (telem.connected) {
            if (m_alertBleDisconnectActive) {
                // Resolved
                m_alertBleDisconnectActive = false;
                broadcast("✅ <b>ВІДНОВЛЕНО ЗВ'ЯЗОК З BMS!</b>\nESP32-C6 знову успішно отримує телеметрію через BLE.");
            }
            m_wasBleConnected = true;
            m_bleDisconnectStartTime = 0;
        } else {
            if (m_wasBleConnected) {
                if (m_bleDisconnectStartTime == 0) m_bleDisconnectStartTime = now;
                // Alert if disconnected for > 90 seconds
                if (now - m_bleDisconnectStartTime > 90000 && !m_alertBleDisconnectActive) {
                    m_alertBleDisconnectActive = true;
                    broadcast("⚠️ <b>УВАГА: ВТРАТА ЗВ'ЯЗКУ З BMS!</b>\nESP32-C6 не може з'єднатися з BMS через Bluetooth вже понад 90 секунд.");
                }
            }
            return; // If not connected, cannot check delta or temps
        }

        // Require at least one valid decoded telemetry packet before evaluating battery alerts!
        // Prevents false "0.00% / 0.00V / C0" alerts right after boot or BLE reconnect.
        if (!telem.has_valid_data || telem.total_voltage < 5.0f || telem.min_cell_v < 0.5f) {
            return;
        }

        // 2. High Cell Imbalance Alert (ΔV > alert_delta_mv, 2-sample debounce)
        float deltaMv = telem.delta_cell_v * 1000.0f;
        if (deltaMv >= m_config.alert_delta_mv) {
            if (m_deltaStreak < 10) m_deltaStreak++;
            if (m_deltaStreak >= 2 && (!m_alertDeltaActive || (now - m_lastDeltaAlertTime > ALERT_COOLDOWN_MS))) {
                m_alertDeltaActive = true;
                m_lastDeltaAlertTime = now;
                DIAG_LOG("ALERT", "DeltaV=%.0fmV (min=C%u:%.3fV max=C%u:%.3fV)", deltaMv, telem.min_cell_idx, telem.min_cell_v, telem.max_cell_idx, telem.max_cell_v);
                String alert = "🚨 <b>КРИТИЧНИЙ ДИСБАЛАНС КОМІРОК!</b>\n\n"
                               "• Поточний дисбаланс: <b>" + String(deltaMv, 0) + " mV</b> (поріг: " + String(m_config.alert_delta_mv) + " mV)\n"
                               "• Найнижча комірка: C" + String(telem.min_cell_idx) + " (<code>" + String(telem.min_cell_v, 3) + " V</code>) 🔻\n"
                               "• Найвища комірка: C" + String(telem.max_cell_idx) + " (<code>" + String(telem.max_cell_v, 3) + " V</code>) 🔺\n"
                               "• Стан балансира: " + String(telem.balancing_active ? "⚡ Активний" : "⚪ Не активний");
                broadcast(alert, buildCellsKeyboard());
            }
        } else {
            m_deltaStreak = 0;
            if (m_alertDeltaActive && deltaMv <= (m_config.alert_delta_mv * 0.6f)) {
                // Imbalance normalized (hysteresis at 60% of threshold)
                m_alertDeltaActive = false;
                broadcast("✅ <b>НОРМАЛІЗАЦІЯ ДИСБАЛАНСУ:</b>\nРізниця напруг комірок знизилася до безпечних <b>" + String(deltaMv, 0) + " mV</b>.");
            }
        }

        // 3. Overheat Alert (Temp > alert_temp_c, 2-sample debounce)
        float maxTemp = max(telem.temp_mos, max(telem.temp_sensor1, telem.temp_sensor2));
        if (maxTemp >= m_config.alert_temp_c) {
            if (m_tempStreak < 10) m_tempStreak++;
            if (m_tempStreak >= 2 && (!m_alertTempActive || (now - m_lastTempAlertTime > ALERT_COOLDOWN_MS))) {
                m_alertTempActive = true;
                m_lastTempAlertTime = now;
                DIAG_LOG("ALERT", "Overheat maxT=%.1fC (MOS=%.1f T1=%.1f T2=%.1f)", maxTemp, telem.temp_mos, telem.temp_sensor1, telem.temp_sensor2);
                String alert = "🔥 <b>УВАГА: ПЕРЕГРІВ АКБ / СИЛОВИХ MOSFET!</b>\n\n"
                               "• Максимальна температура: <b>" + String(maxTemp, 1) + "°C</b> (поріг: " + String(m_config.alert_temp_c) + "°C)\n"
                               "• Датчик MOSFET: <code>" + String(telem.temp_mos, 1) + "°C</code>\n"
                               "• Сенсор Т1: <code>" + String(telem.temp_sensor1, 1) + "°C</code> | Т2: <code>" + String(telem.temp_sensor2, 1) + "°C</code>";
                broadcast(alert, buildStatusKeyboard());
            }
        } else {
            m_tempStreak = 0;
            if (m_alertTempActive && maxTemp <= (m_config.alert_temp_c - 6)) {
                // Overheat normalized
                m_alertTempActive = false;
                broadcast("✅ <b>НОРМАЛІЗАЦІЯ ТЕМПЕРАТУРИ:</b>\nТемпература опустилася до безпечного рівня <b>" + String(maxTemp, 1) + "°C</b>.");
            }
        }

        // 4. Critical Discharge Alert (SOC <= alert_low_soc or min_cell_v < 2.80V, 2-sample debounce)
        bool isLowSoc = (telem.soc <= m_config.alert_low_soc) || (telem.min_cell_v > 0.5f && telem.min_cell_v < 2.80f);
        if (isLowSoc) {
            if (m_lowSocStreak < 10) m_lowSocStreak++;
            if (m_lowSocStreak >= 2 && (!m_alertLowSocActive || (now - m_lastLowSocAlertTime > ALERT_COOLDOWN_MS))) {
                m_alertLowSocActive = true;
                m_lastLowSocAlertTime = now;
                DIAG_LOG("ALERT", "LowSOC=%.0f%% V=%.2fV minC%u=%.3fV", telem.soc, telem.total_voltage, telem.min_cell_idx, telem.min_cell_v);
                String alert = "🪫 <b>УВАГА: КРИТИЧНИЙ РОЗРЯД АКБ!</b>\n\n"
                               "• Рівень заряду: <b>" + String(telem.soc) + "%</b> (поріг: " + String(m_config.alert_low_soc) + "%)\n"
                               "• Напруга АКБ: <b>" + String(telem.total_voltage, 2) + " V</b>\n"
                               "• Мінімальна комірка: C" + String(telem.min_cell_idx) + " (<code>" + String(telem.min_cell_v, 3) + " V</code>) 🔻\n"
                               "• Залишок ємності: " + String(telem.capacity_remain, 1) + " Ah";
                broadcast(alert, buildStatusKeyboard());
            }
        } else {
            m_lowSocStreak = 0;
            if (m_alertLowSocActive && telem.soc >= (m_config.alert_low_soc + 5) && telem.min_cell_v >= 3.00f) {
                // SOC normalized
                m_alertLowSocActive = false;
                broadcast("✅ <b>НОРМАЛІЗАЦІЯ ЗАРЯДУ:</b>\nРівень заряду зріс до <b>" + String(telem.soc) + "%</b> (" + String(telem.total_voltage, 2) + "V).");
            }
        }
    }

    // Configurable SOC milestone notifications (e.g. 90% charged, 50% half-used, 20% alarm)
    void checkSocMilestones() {
        if (!m_bleClient) return;
        if (!m_config.soc_notify_high_en && !m_config.soc_notify_mid_en && !m_config.soc_notify_low_en) return;

        BmsTelemetry telem = m_bleClient->getTelemetry();
        if (!telem.connected || !telem.has_valid_data || telem.total_voltage < 1.0f) return;

        uint8_t soc = (uint8_t)constrain((int)roundf(telem.soc), 0, 100);

        // Initialize baseline on first valid reading so reboot doesn't spam current state
        if (!m_socTrackerInitialized) {
            m_socHighSent = (soc >= m_config.soc_notify_high_pct);
            m_socMidSent  = (soc <= m_config.soc_notify_mid_pct);
            m_socLowSent  = (soc <= m_config.soc_notify_low_pct);
            m_socTrackerInitialized = true;
            return;
        }

        // 1. Charged milestone (e.g. >= 90%)
        if (m_config.soc_notify_high_en) {
            if (soc >= m_config.soc_notify_high_pct && !m_socHighSent) {
                m_socHighSent = true;
                DIAG_LOG("SOC", "Milestone HIGH reached: %u%% (>=%u%%)", soc, m_config.soc_notify_high_pct);
                String msg = "🔋 <b>АКБ ЗАРЯДЖЕНА (" + String(soc) + "%)!</b>\n\n"
                             "• Заряд: <b>" + String(soc) + "%</b> (" + String(telem.capacity_remain, 1) + " / " + String(telem.capacity_nominal, 1) + " Ah)\n"
                             "• Напруга: <code>" + String(telem.total_voltage, 2) + " V</code> | Струм: <code>" + String(telem.current >= 0 ? "+" : "") + String(telem.current, 2) + " A</code>\n"
                             "✅ <i>АКБ заряджена, все норм.</i>";
                broadcast(msg, buildStatusKeyboard());
            } else if (m_socHighSent && soc + SOC_HYSTERESIS_PCT <= m_config.soc_notify_high_pct) {
                m_socHighSent = false;
            }
        }

        // 2. Half-used milestone (e.g. <= 50%)
        if (m_config.soc_notify_mid_en) {
            if (soc <= m_config.soc_notify_mid_pct && !m_socMidSent) {
                m_socMidSent = true;
                DIAG_LOG("SOC", "Milestone MID reached: %u%% (<=%u%%)", soc, m_config.soc_notify_mid_pct);
                String msg = "⚠️ <b>ПОЛОВИНА ЗАРЯДУ ВИКОРИСТАНА (" + String(soc) + "%)!</b>\n\n"
                             "• Заряд: <b>" + String(soc) + "%</b> (" + String(telem.capacity_remain, 1) + " / " + String(telem.capacity_nominal, 1) + " Ah)\n"
                             "• Напруга: <code>" + String(telem.total_voltage, 2) + " V</code> | Струм: <code>" + String(telem.current >= 0 ? "+" : "") + String(telem.current, 2) + " A</code>\n"
                             "💡 <i>Увага: використана половина заряду батареї.</i>";
                broadcast(msg, buildStatusKeyboard());
            } else if (m_socMidSent && soc >= (m_config.soc_notify_mid_pct + SOC_HYSTERESIS_PCT)) {
                m_socMidSent = false;
            }
        }

        // 3. Low-battery alarm milestone (e.g. <= 20%)
        if (m_config.soc_notify_low_en) {
            if (soc <= m_config.soc_notify_low_pct && !m_socLowSent) {
                m_socLowSent = true;
                DIAG_LOG("SOC", "Milestone LOW reached: %u%% (<=%u%%)", soc, m_config.soc_notify_low_pct);
                String msg = "🚨 <b>АЛАРМ: НИЗЬКИЙ ЗАРЯД АКБ (" + String(soc) + "%)!</b>\n\n"
                             "• Заряд: <b>" + String(soc) + "%</b> (" + String(telem.capacity_remain, 1) + " / " + String(telem.capacity_nominal, 1) + " Ah)\n"
                             "• Напруга: <code>" + String(telem.total_voltage, 2) + " V</code> | Струм: <code>" + String(telem.current >= 0 ? "+" : "") + String(telem.current, 2) + " A</code>\n"
                             "⚡ <i>Аларм! Скоро залишимось без світла.</i>";
                broadcast(msg, buildStatusKeyboard());
            } else if (m_socLowSent && soc >= (m_config.soc_notify_low_pct + SOC_HYSTERESIS_PCT)) {
                m_socLowSent = false;
            }
        }
    }
};
