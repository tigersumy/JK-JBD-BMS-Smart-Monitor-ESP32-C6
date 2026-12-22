#pragma once

#include <Arduino.h>
#include <NimBLEDevice.h>
#include <vector>
#include "BmsProtocol.h"
#include "Config.h"

struct BleDiscoveredDevice {
    String name;
    String address;
    int rssi;
    String bms_type;
    uint8_t addr_type = 0;
};

class BmsBleClient {
public:
    BmsBleClient();
    bool init();
    void loop();

    void setTargetConfig(const AppConfig& cfg);
    BmsTelemetry getTelemetry() {
        if (m_mutex && xSemaphoreTake(m_mutex, pdMS_TO_TICKS(50)) == pdTRUE) {
            BmsTelemetry copy = m_telemetry;
            xSemaphoreGive(m_mutex);
            return copy;
        }
        return m_telemetry;
    }
    const AppConfig& getConfig() const { return m_config; }

    // Control functions
    bool setCharging(bool enable);
    bool setDischarging(bool enable);
    bool setBalancer(bool enable);
    void disconnect();
    void reconnect();
    void setOtaPaused(bool paused);
    bool isOtaPaused() const { return m_otaPaused; }

    // Scanner functions
    void startScan(uint32_t durationSeconds = 5);
    String performScanSync(uint32_t durationSeconds = 3);
    bool isScanning() const { return m_isScanning; }
    std::vector<BleDiscoveredDevice> getDiscoveredDevices();
    String getDiscoveredDevicesJson();

    // Diagnostic counters
    uint32_t getReconnectCount() const { return m_reconnectCount; }
    uint32_t getRxOkCount() const { return m_rxOkCount; }
    uint32_t getRxCrcErrCount() const { return m_rxCrcErrCount; }
    int      getLastDisconnectReason() const { return m_lastDisconnectReason; }
    int      getBleRssi() const {
        return (m_pClient && m_isConnected) ? m_pClient->getRssi() : 0;
    }

private:
    SemaphoreHandle_t m_mutex = nullptr;
    AppConfig m_config;
    BmsTelemetry m_telemetry;

    NimBLEClient* m_pClient = nullptr;
    NimBLERemoteCharacteristic* m_pJbdNotifyChar = nullptr;
    NimBLERemoteCharacteristic* m_pJbdWriteChar  = nullptr;
    NimBLERemoteCharacteristic* m_pJkNotifyChar  = nullptr;
    NimBLERemoteCharacteristic* m_pJkWriteChar   = nullptr;
    NimBLERemoteCharacteristic* m_pDalyNotifyChar = nullptr;
    NimBLERemoteCharacteristic* m_pDalyWriteChar  = nullptr;
    bool                        m_dalyWriteWithResponse = false;
    NimBLERemoteCharacteristic* m_pAntNotifyChar = nullptr;
    NimBLERemoteCharacteristic* m_pAntWriteChar  = nullptr;
    NimBLERemoteCharacteristic* m_pRedodoNotifyChar = nullptr;
    NimBLERemoteCharacteristic* m_pRedodoWriteChar  = nullptr;

    bool m_isConnected = false;
    bool m_isScanning  = false;
    volatile bool m_otaPaused = false;
    uint32_t m_lastPollTime = 0;
    uint32_t m_lastJkPollTime = 0;
    uint32_t m_lastScanStartTime = 0;
    uint32_t m_lastConnectAttempt = 0;
    uint8_t  m_pollStep = 0;
    uint8_t  m_preferredAddrType = BLE_ADDR_PUBLIC;
    uint8_t  m_connectFailStreak = 0;
    bool     m_hasConnectedOnce = false;

    // Diagnostic counters
    uint32_t m_reconnectCount = 0;
    uint32_t m_rxOkCount = 0;
    uint32_t m_rxCrcErrCount = 0;
    int      m_lastDisconnectReason = 0;

    std::vector<BleDiscoveredDevice> m_discoveredDevices;
    std::vector<uint8_t> m_rxBuffer;

    bool connectToDevice(const NimBLEAddress& address, const String& name, uint8_t forcedType = BMS_TYPE_AUTO);

    // JBD protocol handlers
    void handleJbdPacket(const uint8_t* data, size_t len);
    void sendJbdCommand(uint8_t cmd, uint8_t reg, const uint8_t* payload = nullptr, uint8_t len = 0);
    bool writeJbdFetState(uint8_t newFetMask);

    // JK protocol handlers
    static uint8_t calcJkCrc(const uint8_t* data, size_t len);
    std::vector<uint8_t> buildJkFrame(uint8_t address, uint32_t value, uint8_t length);
    void handleJkPacket(const uint8_t* data, size_t len);
    void decodeJkCellInfo(const std::vector<uint8_t>& data);
    void decodeJkSettings(const std::vector<uint8_t>& data);
    void sendJkPollRequest();
    bool writeJkRegister(uint8_t reg, uint32_t value, uint8_t length = 4);

    // Daly protocol handlers
    static uint8_t calcDalyChecksum(const uint8_t* buf, size_t len);
    void sendDalyCommand(uint8_t cmdId, const uint8_t* payload = nullptr);
    void handleDalyPacket(const uint8_t* data, size_t len);
    void decodeDalyTelemetry(uint8_t cmdId, const uint8_t* payload);

    // Ant protocol handlers
    void sendAntPollRequest();
    bool sendAntSwitchCommand(uint8_t cmd, uint8_t state);
    void handleAntPacket(const uint8_t* data, size_t len);
    void decodeAntLegacyTelemetry(const uint8_t* frame);

    // Redodo / LiTime protocol handlers
    void sendRedodoPollRequest();
    void handleRedodoPacket(const uint8_t* data, size_t len);
    void decodeRedodoTelemetry(const uint8_t* frame);

    // BLE Callbacks
    friend class BmsScanCallbacks;
    friend class BmsClientCallbacks;
    friend class BmsNotifyCallbacks;
};
