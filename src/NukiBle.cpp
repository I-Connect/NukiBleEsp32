/**
 * @file NukiBle.cpp
 *
 * Created: 2022
 * License: GNU GENERAL PUBLIC LICENSE (see LICENSE)
 *
 * This library implements the communication from an ESP32 via BLE to a Nuki smart lock.
 * Based on the Nuki Smart Lock API V2.2.1
 * https://developer.nuki.io/page/nuki-smart-lock-api-2/2/
 *
 */

#include "NukiBle.h"
#include "NukiLockUtils.h"
#include "NukiUtils.h"
#include "string.h"
#include <algorithm>
#include "sodium/crypto_core_hsalsa20.h"
#include "sodium/crypto_auth_hmacsha256.h"
#include "sodium/crypto_secretbox.h"
#include "NimBLEBeacon.h"

namespace Nuki {

NukiBle::NukiBle(const std::string& deviceName,
                 const uint32_t deviceId,
                 const NimBLEUUID pairingServiceUUID,
                 const NimBLEUUID pairingServiceUltraUUID,
                 const NimBLEUUID deviceServiceUUID,
                 const NimBLEUUID gdioUUID,
                 const NimBLEUUID gdioUltraUUID,
                 const NimBLEUUID userDataUUID,
                 const std::string preferencedId)
  : deviceName(deviceName),
    deviceId(deviceId),
    pairingServiceUUID(pairingServiceUUID),
    pairingServiceUltraUUID(pairingServiceUltraUUID),
    deviceServiceUUID(deviceServiceUUID),
    gdioUUID(gdioUUID),
    gdioUltraUUID(gdioUltraUUID),
    userDataUUID(userDataUUID),
    preferencesId(preferencedId)
{
  rssi = 0;
  lastReceivedBeaconTs = 0;
  lastHeartbeat = 0;

  #ifdef DEBUG_NUKI_CONNECT
  debugNukiConnect = true;
  #endif
  #ifdef DEBUG_NUKI_COMMUNICATION
  debugNukiCommunication = true;
  #endif
  #ifdef DEBUG_NUKI_READABLE_DATA
  debugNukiReadableData = true;
  #endif
  #ifdef DEBUG_NUKI_HEX_DATA
  debugNukiHexData = true;
  #endif
  #ifdef DEBUG_NUKI_COMMAND
  debugNukiCommand = true;
  #endif
}

NukiBle::~NukiBle() {
  if (responseSignal != nullptr) {
    vSemaphoreDelete(responseSignal);
    responseSignal = nullptr;
  }
  if (bleScanner != nullptr) {
    bleScanner->unsubscribe(this);
    bleScanner = nullptr;
  }
}

void NukiBle::initialize(bool initAltConnect) {
  preferences.begin(preferencesId.c_str(), false);
  if (responseSignal == nullptr) {
    responseSignal = xSemaphoreCreateBinary();
  }
  #ifdef NUKI_USE_LATEST_NIMBLE
  if (!NimBLEDevice::isInitialized())
  #else
  if (!NimBLEDevice::getInitialized())
  #endif
  {
    NimBLEDevice::init(deviceName);
  }

  pClient = NimBLEDevice::createClient();
  #if defined(NIMBLE_CPP_VERSION_MAJOR) && NIMBLE_CPP_VERSION_MAJOR >= 3
  pClient->setCallbacks(*this);
  #else
  pClient->setClientCallbacks(this);
  #endif
  #if !defined(CONFIG_IDF_TARGET_ESP32C5)
  pClient->setConnectionParams(12,24,0,600,64,64);
  #endif
  #ifndef NUKI_USE_LATEST_NIMBLE
  if (logger == nullptr) {
    log_d("[%s] Connect timeout %d s", deviceName.c_str(), connectTimeoutSec);
  }
  else
  {
    logger->printf("[%s] Connect timeout %d s\r\n", deviceName.c_str(), connectTimeoutSec);
  }
  pClient->setConnectTimeout(connectTimeoutSec);
  #else
  if (logger == nullptr) {
    log_d("[%s] Connect timeout %d ms", deviceName.c_str(), connectTimeoutSec * 1000);
  }
  else
  {
    logger->printf("[%s] Connect timeout %d ms\r\n", deviceName.c_str(), connectTimeoutSec * 1000);
  }
  pClient->setConnectTimeout(connectTimeoutSec * 1000);
  #endif

  isPaired = retrieveCredentials();

  using namespace std::placeholders;
  callback = std::bind(&NukiBle::notifyCallback, this, _1, _2, _3, _4);
}

#ifdef NUKI_USE_LATEST_NIMBLE
void NukiBle::setPower(esp_power_level_t powerLevel) {
  if (!NimBLEDevice::isInitialized()) {
    NimBLEDevice::init(deviceName);
  }

  int power = 9;

  switch(powerLevel)
  {
    case ESP_PWR_LVL_N12:
      power = -12;
      break;
    case ESP_PWR_LVL_N9:
      power = -9;
      break;
    case ESP_PWR_LVL_N6:
      power = -6;
      break;
    case ESP_PWR_LVL_N3:
      power = -3;
      break;
    case ESP_PWR_LVL_N0:
      power = 0;
      break;
    case ESP_PWR_LVL_P3:
      power = 3;
      break;
    case ESP_PWR_LVL_P6:
      power = 6;
      break;
    case ESP_PWR_LVL_P9:
      power = 9;
      break;
#if !defined(CONFIG_IDF_TARGET_ESP32)
    case ESP_PWR_LVL_P12:
      power = 12;
      break;
    case ESP_PWR_LVL_P15:
      power = 15;
      break;
    case ESP_PWR_LVL_P18:
      power = 18;
      break;
    case ESP_PWR_LVL_P20:
      power = 20;
      break;
#endif
    default:
      power = 9;
      break;
  }

  NimBLEDevice::setPower(power);
}
#else
void NukiBle::setPower(esp_power_level_t powerLevel) {
  if (!NimBLEDevice::getInitialized()) {
    NimBLEDevice::init(deviceName);
  }

  NimBLEDevice::setPower(powerLevel);
}
#endif

void NukiBle::registerBleScanner(BleScanner::Publisher* bleScanner) {
  this->bleScanner = bleScanner;
  bleScanner->subscribe(this);
}

PairingResult NukiBle::pairNuki(AuthorizationIdType idType) {
  authorizationIdType = idType;

  if (retrieveCredentials()) {
    if (debugNukiConnect) {
      logMessage("Already paired");
    }
    isPaired = true;
    return PairingResult::Success;
  }
  PairingResult result = PairingResult::Pairing;

  #ifndef NUKI_64BIT_TIME
  if (pairingLastSeen < millis() - 2000) pairingServiceAvailable = false;
  #else
  if (pairingLastSeen < (esp_timer_get_time() / 1000) - 2000) pairingServiceAvailable = false;
  #endif

  if (pairingServiceAvailable && bleAddress != BLEAddress("", 0)) {
    pairingServiceAvailable = false;
    if (debugNukiConnect) {
      logMessage("Nuki in pairing mode found");
    }
    if (connectBle(bleAddress, true)) {
      PairingState nukiPairingState = generateKeyPair(myPublicKey, myPrivateKey) ? PairingState::InitPairing : PairingState::Timeout;
      while ((nukiPairingState != PairingState::Success) && (nukiPairingState != PairingState::Timeout)) {
        nukiPairingState = pairStateMachine(nukiPairingState);
        extendDisconnectTimeout();
        delay(50);
      }

      if (nukiPairingState == PairingState::Success) {
        saveCredentials();
        result = PairingResult::Success;
        #ifndef NUKI_64BIT_TIME
        lastHeartbeat = millis();
        #else
        lastHeartbeat = (esp_timer_get_time() / 1000);
        #endif
      } else {
        result = PairingResult::Timeout;
      }
      extendDisconnectTimeout();
    }
  } else {
    if (debugNukiConnect) {
      logMessage("No nuki in pairing mode found");
    }
  }

  if (debugNukiConnect) {
    logMessageVar("pairing result %d", (unsigned int)result);
  }

  isPaired = (result == PairingResult::Success);
  return result;
}

void NukiBle::unPairNuki() {
  deleteCredentials();
  isPaired = false;
  if (debugNukiConnect) {
    logMessageVar("[%s] Credentials deleted", deviceName.c_str());
  }
}

void NukiBle::resetHost() {
  if (debugNukiConnect) {
    logMessageVar("[%s] Resetting BLE host", deviceName.c_str());
  }

  ble_hs_sched_reset(0);
}

bool NukiBle::connectBle(const BLEAddress bleAddress, bool pairing) {
  connecting = true;
  bleScanner->enableScanning(false);

  if (debugNukiConnect) {
    #if (ESP_IDF_VERSION < ESP_IDF_VERSION_VAL(5, 0, 0))
    logMessageVar("connecting within: %s", pcTaskGetTaskName(xTaskGetCurrentTaskHandle()));
    #else
    logMessageVar("connecting within: %s", pcTaskGetName(xTaskGetCurrentTaskHandle()));
    #endif
  }

  uint8_t connectRetry = 0;

  while (connectRetry < connectRetries) {
    if(!pClient->isConnected()) {
      #ifdef NUKI_USE_LATEST_NIMBLE
      ble_gap_conn_desc staleConn;
      if (ble_gap_conn_find_by_addr(bleAddress.getBase(), &staleConn) == 0) {
        if (debugNukiConnect) {
          logMessageVar("[%s] Terminating stale connection", deviceName.c_str());
        }
        ble_gap_terminate(staleConn.conn_handle, BLE_ERR_REM_USER_CONN_TERM);
        delay(100);
      }
      #endif
      if (!pClient->connect(bleAddress, refreshServices)) {
        if (debugNukiConnect) {
          logMessageVar("[%s] Failed to connect", deviceName.c_str());
        }
        connectRetry++;
        #ifndef NUKI_NO_WDT_RESET
        esp_task_wdt_reset();
        #endif
        delay(50);
        continue;
      } else {
        refreshServices = false;
      }
    }

    if (debugNukiConnect) {
      if (logger == nullptr) {
        log_d("[%s] Connected to: %s RSSI: %d", deviceName.c_str(), pClient->getPeerAddress().toString().c_str(), pClient->getRssi());
      }
      else
      {
        logger->printf("[%s] Connected to: %s RSSI: %d\r\n", deviceName.c_str(), pClient->getPeerAddress().toString().c_str(), pClient->getRssi());
      }
    }

    if(pairing) {
      if (!registerOnGdioChar()) {
        if (debugNukiConnect) {
          logMessageVar("[%s] Failed to connect on registering GDIO", deviceName.c_str());
        }
        connectRetry++;
        #ifndef NUKI_NO_WDT_RESET
        esp_task_wdt_reset();
        #endif
        delay(50);
        continue;
      }
    } else {
      if (!registerOnUsdioChar()) {
        if (debugNukiConnect) {
          logMessageVar("[%s] Failed to connect on registering USDIO", deviceName.c_str());
        }
        connectRetry++;
        #ifndef NUKI_NO_WDT_RESET
        esp_task_wdt_reset();
        #endif
        delay(50);
        continue;
      }
    }

    bleScanner->enableScanning(true);
    connecting = false;
    return true;
  }

  bleScanner->enableScanning(true);
  connecting = false;
  return false;
}

void NukiBle::updateConnectionState() {
  if (connecting || disconnecting) {
    return;
  }

  #ifndef NUKI_64BIT_TIME
  if (lastStartTimeout != 0 && (millis() - lastStartTimeout > timeoutDuration)) {
  #else
  if (lastStartTimeout != 0 && ((esp_timer_get_time() / 1000) - lastStartTimeout > timeoutDuration)) {
  #endif
    if (pClient) {
      if (pClient->isConnected()) {
        if (debugNukiConnect) {
          logMessage("disconnecting BLE on timeout");
        }

        disconnect();
      }
    }

    lastStartTimeout = 0;
  }
}

void NukiBle::disconnect()
{
  if (disconnecting) {
    return;
  }

  disconnecting = true;

  if (pGdioCharacteristic != nullptr) {
    pGdioCharacteristic->unsubscribe(false);
  }

  pGdioCharacteristic = nullptr;
  pKeyturnerPairingService = nullptr;

  if (pUsdioCharacteristic != nullptr) {
    pUsdioCharacteristic->unsubscribe(false);
  }

  pUsdioCharacteristic = nullptr;
  pKeyturnerDataService = nullptr;


  if (pClient) {
    if (pClient->isConnected()) {
      if (debugNukiConnect) {
        logMessage("Disconnecting BLE");
      }

      countDisconnects++;
      pClient->disconnect();
      int loop = 0;

      while ((countDisconnects > 0 || pClient->isConnected()) && loop < 50) {
        if (debugNukiConnect) {
          logMessage(".");
        }
        loop++;
        delay(100);
      }

      if (pClient->isConnected())
      {
        if (debugNukiConnect) {
          logMessage("Error while disconnecting BLE client");
        }
        eventHandler->notify(EventType::BLE_ERROR_ON_DISCONNECT);
      }
    }
  }

  disconnecting = false;
}

void NukiBle::setDisconnectTimeout(uint32_t timeoutMs) {
  timeoutDuration = timeoutMs;
}

void NukiBle::setGeneralTimeout(uint32_t timeoutMs) {
  generalTimeoutDuration = timeoutMs;
}

  void NukiBle::setCommandTimeout(uint32_t timeoutMs) {
  commandTimeoutDuration = timeoutMs;
}


void NukiBle::setConnectTimeout(uint8_t timeout) {
  connectTimeoutSec = timeout;
}

void NukiBle::setConnectRetries(uint8_t retries) {
  connectRetries = retries;
}

void NukiBle::extendDisconnectTimeout() {
  #ifndef NUKI_64BIT_TIME
  lastStartTimeout = millis();
  lastHeartbeat = millis();
  #else
  lastStartTimeout = (esp_timer_get_time() / 1000);
  lastHeartbeat = (esp_timer_get_time() / 1000);
  #endif
}

#ifndef NUKI_USE_LATEST_NIMBLE
void NukiBle::onResult(BLEAdvertisedDevice* advertisedDevice) {
#else
void NukiBle::onResult(const BLEAdvertisedDevice* advertisedDevice) {
#endif
  if (isPaired) {
    if (bleAddress == advertisedDevice->getAddress()) {
      rssi = advertisedDevice->getRSSI();
      #ifndef NUKI_64BIT_TIME
      lastReceivedBeaconTs = millis();
      #else
      lastReceivedBeaconTs = (esp_timer_get_time() / 1000);
      #endif

      std::string manufacturerData = advertisedDevice->getManufacturerData();
      uint8_t* manufacturerDataPtr = (uint8_t*)manufacturerData.data();
      bool isKeyTurnerUUID = true;
      std::string serviceUUID = deviceServiceUUID.toString();

      #ifndef NUKI_USE_LATEST_NIMBLE
      char* pHex = BLEUtils::buildHexData(nullptr, manufacturerDataPtr, manufacturerData.length());

      size_t len = serviceUUID.length();
      int offset = 0;
      for (int i = 0; i < len; i++) {
        if (serviceUUID[i + offset] == '-') {
          ++offset;
          --len;
        }

        if (pHex[i + 8] != serviceUUID.at(i + offset)) {
          isKeyTurnerUUID = false;
        }
      }

      free(pHex);
      #else
      std::string pHex = advertisedDevice->toString();
      serviceUUID.erase(std::remove(serviceUUID.begin(), serviceUUID.end(), '-'), serviceUUID.end());

      if (pHex.find(serviceUUID) == std::string::npos) {
        isKeyTurnerUUID = false;
      }
      #endif

      if (isKeyTurnerUUID) {
        if (debugNukiConnect) {
          logMessageVar("Nuki Advertising: %s", advertisedDevice->toString().c_str());
        }

        uint8_t cManufacturerData[100];
        manufacturerData.copy((char*)cManufacturerData, manufacturerData.length(), 0);

        if (manufacturerData.length() == 25 && cManufacturerData[0] == 0x4C && cManufacturerData[1] == 0x00) {
          BLEBeacon oBeacon = BLEBeacon();

          #ifndef NUKI_USE_LATEST_NIMBLE
          oBeacon.setData(manufacturerData);
          #else
          oBeacon.setData((uint8_t*)manufacturerData.c_str(), (uint8_t)manufacturerData.length());
          #endif
          if (debugNukiConnect) {
            if (logger == nullptr) {
              log_d("iBeacon ID: %04X Major: %d Minor: %d UUID: %s Power: %d", oBeacon.getManufacturerId(),
                  ENDIAN_CHANGE_U16(oBeacon.getMajor()), ENDIAN_CHANGE_U16(oBeacon.getMinor()),
                  oBeacon.getProximityUUID().toString().c_str(), oBeacon.getSignalPower());
            }
            else
            {
              logger->printf("iBeacon ID: %04X Major: %d Minor: %d UUID: %s Power: %d\r\n", oBeacon.getManufacturerId(),
                  ENDIAN_CHANGE_U16(oBeacon.getMajor()), ENDIAN_CHANGE_U16(oBeacon.getMinor()),
                  oBeacon.getProximityUUID().toString().c_str(), oBeacon.getSignalPower());
            }
          }
          #ifndef NUKI_64BIT_TIME
          lastHeartbeat = millis();
          #else
          lastHeartbeat = (esp_timer_get_time() / 1000);
          #endif
          if ((oBeacon.getSignalPower() & 0x01) > 0) {
            if (eventHandler) {
              eventHandler->notify(EventType::KeyTurnerStatusUpdated);
            }

            statusUpdated = true;
          }
          else if (statusUpdated)
          {
            statusUpdated = false;

            if (eventHandler) {
              eventHandler->notify(EventType::KeyTurnerStatusReset);
            }
          }
        }
      }
    }
  } else {
    if (advertisedDevice->haveServiceData()) {
      if (advertisedDevice->getServiceData(pairingServiceUUID) != "") {
        if (debugNukiConnect) {
          if (logger == nullptr) {
            log_d("Found nuki in pairing state: %s addr: %s", std::string(advertisedDevice->getName()).c_str(), std::string(advertisedDevice->getAddress()).c_str());
          }
          else
          {
            logger->printf("Found nuki in pairing state: %s addr: %s\r\n", std::string(advertisedDevice->getName()).c_str(), std::string(advertisedDevice->getAddress()).c_str());
          }
        }
        bleAddress = advertisedDevice->getAddress();
        pairingServiceAvailable = true;
        smartLockUltra = false;
        #ifndef NUKI_64BIT_TIME
        pairingLastSeen = millis();
        #else
        pairingLastSeen = (esp_timer_get_time() / 1000);
        #endif
      } else if (advertisedDevice->getServiceData(pairingServiceUltraUUID) != "") {
        if (debugNukiConnect) {
          if (logger == nullptr) {
            log_d("Found nuki ultra in pairing state: %s addr: %s", std::string(advertisedDevice->getName()).c_str(), std::string(advertisedDevice->getAddress()).c_str());
          }
          else
          {
            logger->printf("Found nuki ultra in pairing state: %s addr: %s\r\n", std::string(advertisedDevice->getName()).c_str(), std::string(advertisedDevice->getAddress()).c_str());
          }
        }

        if (ultraPinCode == 000000) {
          logMessage("No pairing PIN code set, not pairing with Nuki SmartLock Ultra");
        } else {
          bleAddress = advertisedDevice->getAddress();
          pairingServiceAvailable = true;
          smartLockUltra = true;
          #ifndef NUKI_64BIT_TIME
          pairingLastSeen = millis();
          #else
          pairingLastSeen = (esp_timer_get_time() / 1000);
          #endif
        }
      }
    }
  }
}

Nuki::CmdResult NukiBle::retrieveKeypadEntries(const uint16_t offset, const uint16_t count) {
  NukiLock::Action action;
  unsigned char payload[4] = {0};
  memcpy(payload, &offset, 2);
  memcpy(&payload[2], &count, 2);

  action.cmdType = Nuki::CommandType::CommandWithChallengeAndPin;
  action.command = Command::RequestKeypadCodes;
  memcpy(action.payload, &payload, sizeof(payload));
  action.payloadLen = sizeof(payload);

  listOfKeyPadEntries.clear();
  nrOfReceivedKeypadCodes = 0;
  keypadCodeCountReceived = false;

  #ifndef NUKI_64BIT_TIME
  unsigned long timeNow = millis();
  #else
  int64_t timeNow = (esp_timer_get_time() / 1000);
  #endif
  Nuki::CmdResult result = executeAction(action);

  if (result == Nuki::CmdResult::Success) {
    //wait for return of Keypad Code Count (0x0044)
    while (!keypadCodeCountReceived) {
      #ifndef NUKI_64BIT_TIME
      if (millis() - timeNow > generalTimeoutDuration) {
      #else
      if ((esp_timer_get_time() / 1000) - timeNow > generalTimeoutDuration) {
      #endif
        logMessage("Receive keypad count timeout", 2);
        disconnect();
        return CmdResult::TimeOut;
      }
      delay(10);
    }
    if (debugNukiCommand) {
      logMessageVar("Keypad code count %d", getKeypadEntryCount());
    }

    //wait for return of Keypad Codes (0x0045)
    uint16_t expectedKeypadCodes = getKeypadEntryCount() > offset ? getKeypadEntryCount() - offset : 0;
    if (expectedKeypadCodes > count) {
      expectedKeypadCodes = count;
    }
    #ifndef NUKI_64BIT_TIME
    timeNow = millis();
    #else
    timeNow = (esp_timer_get_time() / 1000);
    #endif
    uint16_t lastReceivedKeypadCodes = 0;
    while (nrOfReceivedKeypadCodes < expectedKeypadCodes) {
      if (nrOfReceivedKeypadCodes != lastReceivedKeypadCodes) {
        lastReceivedKeypadCodes = nrOfReceivedKeypadCodes;
        #ifndef NUKI_64BIT_TIME
        timeNow = millis();
        #else
        timeNow = (esp_timer_get_time() / 1000);
        #endif
      }
      #ifndef NUKI_64BIT_TIME
      if (millis() - timeNow > generalTimeoutDuration) {
      #else
      if ((esp_timer_get_time() / 1000) - timeNow > generalTimeoutDuration) {
      #endif
        logMessage("Receive keypadcodes timeout", 2);
        disconnect();
        return CmdResult::TimeOut;
      }
      delay(10);
    }
    if (debugNukiCommand) {
      logMessageVar("%d codes received", nrOfReceivedKeypadCodes);
    }
  } else {
    logMessage("Retrieve keypad codes from lock failed", 2);
  }
  return result;
}

Nuki::CmdResult NukiBle::addKeypadEntry(NewKeypadEntry newKeypadEntry) {
  //TODO verify data validity, ie check for invalid chars in name
  NukiLock::Action action;

  action.cmdType = Nuki::CommandType::CommandWithChallengeAndPin;
  action.command = Command::AddKeypadCode;
  memcpy(action.payload, &newKeypadEntry, sizeof(NewKeypadEntry));
  action.payloadLen = sizeof(NewKeypadEntry);

  lastKeypadCodeId = 0;
  Nuki::CmdResult result = executeAction(action);
  if (result == Nuki::CmdResult::Success) {
    if (debugNukiReadableData) {
      logMessageVar("addKeyPadEntry, payloadlen: %d", sizeof(NewKeypadEntry));
      printBuffer(action.payload, sizeof(NewKeypadEntry), false, "addKeyPadCode content: ", debugNukiHexData, logger);
      NukiLock::logNewKeypadEntry(newKeypadEntry, debugNukiReadableData, logger);
    }
  }
  return result;
}

Nuki::CmdResult NukiBle::genericCommand(Command command, bool withPin) {
  NukiLock::Action action;

  if (withPin) {
    action.cmdType = Nuki::CommandType::CommandWithChallengeAndPin;
  } else {
    action.cmdType = Nuki::CommandType::CommandWithChallenge;
  }
  action.command = command;

  Nuki::CmdResult result = executeAction(action);
  return result;
}

Nuki::CmdResult NukiBle::requestDailyStatistics() {
  NukiLock::Action action;
  unsigned char payload[5] = {0};
  payload[0] = 0;
  payload[1] = 0;
  payload[2] = 0;
  payload[3] = 0;
  payload[4] = 5;

  action.cmdType = Nuki::CommandType::CommandWithChallengeAndPin;
  action.command = Nuki::Command::RequestDailyStatistics;
  memcpy(action.payload, &payload, sizeof(payload));
  action.payloadLen = sizeof(payload);

  Nuki::CmdResult result = executeAction(action);
  return result;
}

Nuki::CmdResult NukiBle::requestAccessoryInfo(const uint8_t accessoryType, AccessoryInfo* retrievedAccessoryInfo) {
  NukiLock::Action action;

  action.cmdType = Nuki::CommandType::CommandWithChallengeAndPin;
  action.command = Command::RequestAccessoryInfo;
  action.payload[0] = accessoryType;
  action.payloadLen = 1;

  accessoryInfoReceived = false;
  Nuki::CmdResult result = executeAction(action);
  if (result == Nuki::CmdResult::Success) {
    // A device without that accessory completes the command without sending any data.
    if (!accessoryInfoReceived) {
      return Nuki::CmdResult::Failed;
    }
    if (retrievedAccessoryInfo != nullptr) {
      memcpy(retrievedAccessoryInfo, &accessoryInfo, sizeof(AccessoryInfo));
    }
  }
  return result;
}

Nuki::CmdResult NukiBle::requestKeypad2Config(Keypad2Config* retrievedKeypad2Config) {
  NukiLock::Action action;

  action.cmdType = Nuki::CommandType::CommandWithChallenge;
  action.command = Command::GetKeypad2Config;

  keypad2ConfigReceived = false;
  Nuki::CmdResult result = executeAction(action);
  if (result == Nuki::CmdResult::Success) {
    if (!keypad2ConfigReceived) {
      return Nuki::CmdResult::Failed;
    }
    memcpy(retrievedKeypad2Config, &keypad2Config, sizeof(Keypad2Config));
  }
  return result;
}

Nuki::CmdResult NukiBle::setKeypad2Config(NewKeypad2Config newKeypad2Config) {
  if (newKeypad2Config.ledBrightness > 5 || newKeypad2Config.buttonMode > 1 || newKeypad2Config.lockAction > 4) {
    return Nuki::CmdResult::Failed;
  }
  NukiLock::Action action;

  action.cmdType = Nuki::CommandType::CommandWithChallengeAndPin;
  action.command = Command::SetKeypad2Config;
  memcpy(action.payload, &newKeypad2Config, sizeof(NewKeypad2Config));
  action.payloadLen = sizeof(NewKeypad2Config);

  return executeAction(action);
}

Nuki::CmdResult NukiBle::setKeypad2Config(NewKeypad2Config newKeypad2Config, uint8_t nfcMode, uint8_t nfcPollingInterval, uint8_t theftDetection) {
  if (newKeypad2Config.ledBrightness > 5 || newKeypad2Config.buttonMode > 1 || newKeypad2Config.lockAction > 4) {
    return Nuki::CmdResult::Failed;
  }
  NukiLock::Action action;

  action.cmdType = Nuki::CommandType::CommandWithChallengeAndPin;
  action.command = Command::SetKeypad2Config;
  memcpy(action.payload, &newKeypad2Config, sizeof(NewKeypad2Config));
  action.payload[sizeof(NewKeypad2Config)] = nfcMode;
  action.payload[sizeof(NewKeypad2Config) + 1] = nfcPollingInterval;
  action.payload[sizeof(NewKeypad2Config) + 2] = theftDetection;
  action.payloadLen = sizeof(NewKeypad2Config) + 3;

  return executeAction(action);
}

Nuki::CmdResult NukiBle::enableLogging(bool enable) {
  NukiLock::Action action;

  action.cmdType = Nuki::CommandType::CommandWithChallengeAndPin;
  action.command = Command::EnableLogging;
  action.payload[0] = enable ? 1 : 0;
  action.payloadLen = 1;

  return executeAction(action);
}

Nuki::CmdResult NukiBle::requestLoggingEnabled(bool* enabled) {
  NukiLock::Action action;
  // Start index 0, no entries, newest first, with the total count: only the count record comes back.
  unsigned char payload[8] = {0, 0, 0, 0, 0, 0, 1, 1};

  action.cmdType = Nuki::CommandType::CommandWithChallengeAndPin;
  action.command = Command::RequestLogEntries;
  memcpy(action.payload, payload, sizeof(payload));
  action.payloadLen = sizeof(payload);

  Nuki::CmdResult result = executeAction(action);
  if (result == Nuki::CmdResult::Success) {
    *enabled = loggingEnabled;
  }
  return result;
}

Nuki::CmdResult NukiBle::updateKeypadEntry(UpdatedKeypadEntry updatedKeyPadEntry) {
  //TODO verify data validity
  NukiLock::Action action;

  action.cmdType = Nuki::CommandType::CommandWithChallengeAndPin;
  action.command = Command::UpdateKeypadCode;
  memcpy(action.payload, &updatedKeyPadEntry, sizeof(UpdatedKeypadEntry));
  action.payloadLen = sizeof(UpdatedKeypadEntry);

  Nuki::CmdResult result = executeAction(action);
  if (result == Nuki::CmdResult::Success) {
    if (debugNukiReadableData) {
      logMessageVar("addKeyPadEntry, payloadlen: %d", sizeof(UpdatedKeypadEntry));
      printBuffer(action.payload, sizeof(UpdatedKeypadEntry), false, "updatedKeypad content: ", debugNukiHexData, logger);
      NukiLock::logUpdatedKeypadEntry(updatedKeyPadEntry, debugNukiReadableData, logger);
    }
  }
  return result;
}

void NukiBle::getFingerprintEntries(std::list<FingerprintEntry>* requestedFingerprintEntries) {
  requestedFingerprintEntries->clear();
  std::list<FingerprintEntry>::iterator it = listOfFingerprintEntries.begin();
  while (it != listOfFingerprintEntries.end()) {
    requestedFingerprintEntries->push_back(*it);
    it++;
  }
}

void NukiBle::getKeypadEntries(std::list<KeypadEntry>* requestedKeypadCodes) {
  requestedKeypadCodes->clear();
  std::list<KeypadEntry>::iterator it = listOfKeyPadEntries.begin();
  while (it != listOfKeyPadEntries.end()) {
    requestedKeypadCodes->push_back(*it);
    it++;
  }
}

uint16_t NukiBle::getKeypadEntryCount() {
  return nrOfKeypadCodes;
}

CmdResult NukiBle::deleteKeypadEntry(uint16_t id) {
  NukiLock::Action action;
  unsigned char payload[2] = {0};
  memcpy(payload, &id, 2);

  action.cmdType = CommandType::CommandWithChallengeAndPin;
  action.command = Command::RemoveKeypadCode;
  memcpy(action.payload, &payload, sizeof(payload));
  action.payloadLen = sizeof(payload);

  return executeAction(action);
}

Nuki::CmdResult NukiBle::retrieveFingerprintEntries() {
  NukiLock::Action action;

  action.cmdType = Nuki::CommandType::CommandWithChallengeAndPin;
  action.command = Command::RequestFingerprintEntries;

  listOfFingerprintEntries.clear();

  return executeAction(action);
}

Nuki::CmdResult NukiBle::updateFingerprintEntry(const uint8_t fingerprintId[32], const uint8_t name[20]) {
  NukiLock::Action action;

  action.cmdType = Nuki::CommandType::CommandWithChallengeAndPin;
  action.command = Command::UpdateFingerprintEntry;
  memcpy(action.payload, fingerprintId, 32);
  memcpy(&action.payload[32], name, 20);
  action.payloadLen = 52;

  return executeAction(action);
}

Nuki::CmdResult NukiBle::deleteFingerprintEntry(const uint8_t fingerprintId[32]) {
  NukiLock::Action action;

  action.cmdType = Nuki::CommandType::CommandWithChallengeAndPin;
  action.command = Command::RemoveFingerprintEntry;
  memcpy(action.payload, fingerprintId, 32);
  action.payloadLen = 32;

  return executeAction(action);
}

Nuki::CmdResult NukiBle::retrieveAuthorizationEntries(const uint16_t offset, const uint16_t count) {
  NukiLock::Action action;
  unsigned char payload[4] = {0};
  memcpy(payload, &offset, 2);
  memcpy(&payload[2], &count, 2);

  action.cmdType = Nuki::CommandType::CommandWithChallengeAndPin;
  action.command = Command::RequestAuthorizationEntries;
  memcpy(action.payload, &payload, sizeof(payload));
  action.payloadLen = sizeof(payload);

  listOfAuthorizationEntries.clear();

  return executeAction(action);
}

void NukiBle::getAuthorizationEntries(std::list<AuthorizationEntry>* requestedAuthorizationEntries) {
  requestedAuthorizationEntries->clear();
  std::list<AuthorizationEntry>::iterator it = listOfAuthorizationEntries.begin();
  while (it != listOfAuthorizationEntries.end()) {
    requestedAuthorizationEntries->push_back(*it);
    it++;
  }
}

Nuki::CmdResult NukiBle::addAuthorizationEntry(NewAuthorizationEntry newAuthorizationEntry) {
  //TODO verify data validity
  NukiLock::Action action;
  unsigned char payload[sizeof(NewAuthorizationEntry)] = {0};
  memcpy(payload, &newAuthorizationEntry, sizeof(NewAuthorizationEntry));

  action.cmdType = Nuki::CommandType::CommandWithChallengeAndPin;
  action.command = Command::AuthorizationDatInvite;
  memcpy(action.payload, &payload, sizeof(NewAuthorizationEntry));
  action.payloadLen = sizeof(NewAuthorizationEntry);

  Nuki::CmdResult result = executeAction(action);
  if (result == Nuki::CmdResult::Success) {
    if (debugNukiReadableData) {
      logMessageVar("addAuthorizationEntry, payloadlen: %d", sizeof(NewAuthorizationEntry));
      printBuffer(action.payload, sizeof(NewAuthorizationEntry), false, "addAuthorizationEntry content: ", debugNukiHexData, logger);
      NukiLock::logNewAuthorizationEntry(newAuthorizationEntry, debugNukiReadableData, logger);
    }
  }
  return result;
}

Nuki::CmdResult NukiBle::deleteAuthorizationEntry(uint32_t id) {
  NukiLock::Action action;
  unsigned char payload[4] = {0};
  memcpy(payload, &id, 4);

  action.cmdType = CommandType::CommandWithChallengeAndPin;
  action.command = Command::RemoveUserAuthorization;
  memcpy(action.payload, &payload, sizeof(payload));
  action.payloadLen = sizeof(payload);

  return executeAction(action);
}

Nuki::CmdResult NukiBle::updateAuthorizationEntry(UpdatedAuthorizationEntry updatedAuthorizationEntry) {
  //TODO verify data validity
  NukiLock::Action action;
  unsigned char payload[sizeof(UpdatedAuthorizationEntry)] = {0};
  memcpy(payload, &updatedAuthorizationEntry, sizeof(UpdatedAuthorizationEntry));

  action.cmdType = Nuki::CommandType::CommandWithChallengeAndPin;
  action.command = Command::UpdateAuthorization;
  memcpy(action.payload, &payload, sizeof(UpdatedAuthorizationEntry));
  action.payloadLen = sizeof(UpdatedAuthorizationEntry);

  Nuki::CmdResult result = executeAction(action);
  if (result == Nuki::CmdResult::Success) {
    if (debugNukiReadableData) {
      logMessageVar("addAuthorizationEntry, payloadlen: %d", sizeof(UpdatedAuthorizationEntry));
      printBuffer(action.payload, sizeof(UpdatedAuthorizationEntry), false, "updatedKeypad content: ", debugNukiHexData, logger);
      NukiLock::logUpdatedAuthorizationEntry(updatedAuthorizationEntry, debugNukiReadableData, logger);
    }
  }
  return result;
}

uint16_t NukiBle::getLogEntryCount() {
  return logEntryCount;
}

Nuki::CmdResult NukiBle::setSecurityPin(const uint16_t newSecurityPin) {
  NukiLock::Action action;
  unsigned char payload[2] = {0};
  memcpy(payload, &newSecurityPin, 2);

  action.cmdType = Nuki::CommandType::CommandWithChallengeAndPin;
  action.command = Command::SetSecurityPin;
  memcpy(action.payload, &payload, sizeof(payload));
  action.payloadLen = sizeof(payload);

  Nuki::CmdResult result = executeAction(action);
  if (result == Nuki::CmdResult::Success) {
    pinCode = newSecurityPin;
    saveCredentials();
  }
  return result;
}

Nuki::CmdResult NukiBle::setUltraPin(const uint32_t newSecurityPin) {
  NukiLock::Action action;
  unsigned char payload[4] = {0};
  memcpy(payload, &newSecurityPin, 4);

  action.cmdType = Nuki::CommandType::CommandWithChallengeAndPin;
  action.command = Command::SetSecurityPin;
  memcpy(action.payload, &payload, sizeof(payload));
  action.payloadLen = sizeof(payload);

  Nuki::CmdResult result = executeAction(action);
  if (result == Nuki::CmdResult::Success) {
    ultraPinCode = newSecurityPin;
    saveCredentials();
  }
  return result;
}

Nuki::CmdResult NukiBle::verifySecurityPin() {
  NukiLock::Action action;

  action.cmdType = Nuki::CommandType::CommandWithChallengeAndPin;
  action.command = Command::VerifySecurityPin;
  action.payloadLen = 0;

  Nuki::CmdResult result = executeAction(action);
  if (result == Nuki::CmdResult::Success) {
    if (debugNukiReadableData) {
      logMessage("Verify security pin code success");
    }
  }
  return result;
}

Nuki::CmdResult NukiBle::requestCalibration() {
  NukiLock::Action action;

  action.cmdType = Nuki::CommandType::CommandWithChallengeAndPin;
  action.command = Command::RequestCalibration;
  action.payloadLen = 0;

  Nuki::CmdResult result = executeAction(action);
  if (result == Nuki::CmdResult::Success) {
    if (debugNukiReadableData) {
      logMessage("Calibration executed");
    }
  }
  return result;
}

Nuki::CmdResult NukiBle::requestReboot() {
  NukiLock::Action action;

  action.cmdType = Nuki::CommandType::CommandWithChallengeAndPin;
  action.command = Command::RequestReboot;
  action.payloadLen = 0;

  Nuki::CmdResult result = executeAction(action);
  if (result == Nuki::CmdResult::Success) {
    if (debugNukiReadableData) {
      logMessage("Reboot executed");
    }
  }
  return result;
}

Nuki::CmdResult NukiBle::updateTime(TimeValue time) {
  NukiLock::Action action;
  unsigned char payload[sizeof(TimeValue)] = {0};
  memcpy(payload, &time, sizeof(TimeValue));

  action.cmdType = Nuki::CommandType::CommandWithChallengeAndPin;
  action.command = Command::UpdateTime;
  memcpy(action.payload, &payload, sizeof(TimeValue));
  action.payloadLen = sizeof(TimeValue);

  Nuki::CmdResult result = executeAction(action);
  if (result == Nuki::CmdResult::Success) {
    if (debugNukiReadableData) {
      if (logger == nullptr) {
        log_d("Time set: %d-%d-%d %d:%d:%d", time.year, time.month, time.day, time.hour, time.minute, time.second);
      }
      else
      {
        logger->printf("Time set: %d-%d-%d %d:%d:%d\r\n", time.year, time.month, time.day, time.hour, time.minute, time.second);
      }
    }
  }
  return result;
}

bool NukiBle::saveSecurityPincode(const uint16_t pinCode) {
  if (preferences.putBytes(SECURITY_PINCODE_STORE_NAME, &pinCode, 2) == 2) {
    this->pinCode = pinCode;
    return true;
  }
  return false;
}

bool NukiBle::saveUltraPincode(const uint32_t pinCode, bool save) {
  if (sizeof(pinCode) == 4) {
    if (save) {
      preferences.putBytes(ULTRA_PINCODE_STORE_NAME, &pinCode, 4);
    }
    this->ultraPinCode = pinCode;
    return true;
  }
  return false;
}

void NukiBle::saveCredentials() {
  unsigned char currentBleAddress[6];
  unsigned char storedBleAddress[6];
  uint16_t defaultPincode = 0;
  #ifdef NUKI_USE_LATEST_NIMBLE
  currentBleAddress[0] = bleAddress.getVal()[5];
  currentBleAddress[1] = bleAddress.getVal()[4];
  currentBleAddress[2] = bleAddress.getVal()[3];
  currentBleAddress[3] = bleAddress.getVal()[2];
  currentBleAddress[4] = bleAddress.getVal()[1];
  currentBleAddress[5] = bleAddress.getVal()[0];
  #else
  currentBleAddress[0] = bleAddress.getNative()[5];
  currentBleAddress[1] = bleAddress.getNative()[4];
  currentBleAddress[2] = bleAddress.getNative()[3];
  currentBleAddress[3] = bleAddress.getNative()[2];
  currentBleAddress[4] = bleAddress.getNative()[1];
  currentBleAddress[5] = bleAddress.getNative()[0];
  #endif
  preferences.getBytes(BLE_ADDRESS_STORE_NAME, storedBleAddress, 6);

  preferences.putBool(ULTRA_STORE_NAME, isLockUltra());

  if (isLockUltra()) {
    preferences.putBytes(ULTRA_PINCODE_STORE_NAME, &ultraPinCode, 4);
  } else {
    if (compareCharArray(currentBleAddress, storedBleAddress, 6)) {
      //only store earlier retreived pin code if address is the same
      //otherwise it is a different/new lock
      preferences.putBytes(SECURITY_PINCODE_STORE_NAME, &pinCode, 2);
    } else {
      preferences.putBytes(SECURITY_PINCODE_STORE_NAME, &defaultPincode, 2);
    }
  }

  if ((preferences.putBytes(BLE_ADDRESS_STORE_NAME, currentBleAddress, 6) == 6)
      && (preferences.putBytes(SECRET_KEY_STORE_NAME, secretKeyK, 32) == 32)
      && (preferences.putBytes(AUTH_ID_STORE_NAME, authorizationId, 4) == 4)
     ) {
    if (debugNukiConnect) {
      logMessage("Credentials saved:");
      printBuffer(secretKeyK, sizeof(secretKeyK), false, SECRET_KEY_STORE_NAME, debugNukiHexData, logger);
      printBuffer(currentBleAddress, 6, false, BLE_ADDRESS_STORE_NAME, debugNukiHexData, logger);
      printBuffer(authorizationId, sizeof(authorizationId), false, AUTH_ID_STORE_NAME, debugNukiHexData, logger);

      if (isLockUltra()) {
        logMessageVar("pincode: %d", ultraPinCode);
      } else {
        logMessageVar("pincode: %d", pinCode);
      }
    }
  } else {
    logMessage("ERROR saving credentials", 1);
  }
}

uint16_t NukiBle::getSecurityPincode() {
  uint16_t storedPincode = 0000;
  if ((preferences.getBytes(SECURITY_PINCODE_STORE_NAME, &storedPincode, 2) > 0)) {
    return storedPincode;
  }
  return 0;
}

uint32_t NukiBle::getUltraPincode() {
  uint32_t storedPincode = 000000;
  if ((preferences.getBytes(ULTRA_PINCODE_STORE_NAME, &storedPincode, 4) > 0)) {
    return storedPincode;
  }
  return 0;
}

void NukiBle::getMacAddress(char* macAddress) {
  unsigned char buf[6];
  if ((preferences.getBytes(BLE_ADDRESS_STORE_NAME, buf, 6) > 0)) {
    BLEAddress address = BLEAddress(buf, 0);
    sprintf(macAddress, "%s", address.toString().c_str());
  }
}

bool NukiBle::retrieveCredentials() {
  //TODO check on empty (invalid) credentials?
  unsigned char buff[6];

  if ((preferences.getBytes(BLE_ADDRESS_STORE_NAME, buff, 6) > 0)
      && (preferences.getBytes(SECRET_KEY_STORE_NAME, secretKeyK, 32) > 0)
      && (preferences.getBytes(AUTH_ID_STORE_NAME, authorizationId, 4) > 0)
     ) {
    bleAddress = BLEAddress(buff, 0);

    if (debugNukiConnect) {
      logMessageVar("[%s] Credentials retrieved :", deviceName.c_str());
      printBuffer(secretKeyK, sizeof(secretKeyK), false, SECRET_KEY_STORE_NAME, debugNukiHexData, logger);
      logMessageVar("bleAddress: %s", bleAddress.toString().c_str());
      printBuffer(authorizationId, sizeof(authorizationId), false, AUTH_ID_STORE_NAME, debugNukiHexData, logger);
    }

    if (isCharArrayEmpty(secretKeyK, sizeof(secretKeyK)) || isCharArrayEmpty(authorizationId, sizeof(authorizationId))) {
      logMessage("secret key OR authorizationId is empty: not paired", 2);
      return false;
    }

    smartLockUltra = preferences.getBool(ULTRA_STORE_NAME, false);

    if (isLockUltra()) {
      preferences.getBytes(ULTRA_PINCODE_STORE_NAME, &ultraPinCode, 4);

      if (ultraPinCode == 0) {
        logMessage("Pincode is 000000, probably not defined", 2);
      }
    } else {
      preferences.getBytes(SECURITY_PINCODE_STORE_NAME, &pinCode, 2);

      if (pinCode == 0) {
        logMessage("Pincode is 000000, probably not defined", 2);
      }
    }
  } else {
    logMessage("Not paired", 1);
    return false;
  }

  return true;
}

void NukiBle::deleteCredentials() {
  unsigned char emptySecretKeyK[32] = {0x00};
  unsigned char emptyAuthorizationId[4] = {0x00};
  preferences.putBytes(SECRET_KEY_STORE_NAME, emptySecretKeyK, 32);
  preferences.putBytes(AUTH_ID_STORE_NAME, emptyAuthorizationId, 4);
  preferences.putBool(ULTRA_STORE_NAME, false);
  // preferences.remove(SECRET_KEY_STORE_NAME);
  // preferences.remove(AUTH_ID_STORE_NAME);

  if (debugNukiConnect) {
    logMessage("Credentials deleted");
  }
}

PairingState NukiBle::pairStateMachine(const PairingState nukiPairingState) {
  switch (nukiPairingState) {
    case PairingState::InitPairing: {
      memset(challengeNonceK, 0, sizeof(challengeNonceK));
      memset(remotePublicKey, 0, sizeof(remotePublicKey));
      receivedStatus = 0xff;
      #ifndef NUKI_64BIT_TIME
      timeNow = millis();
      #else
      timeNow = (esp_timer_get_time() / 1000);
      #endif
      nukiPairingResultState = PairingState::ReqRemPubKey;
    }
    case PairingState::ReqRemPubKey: {
      //Request remote public key (Sent message should be 0100030027A7)
      if (debugNukiConnect) {
        logMessage("##################### REQUEST REMOTE PUBLIC KEY #########################");
      }
      unsigned char buff[sizeof(Command)];
      uint16_t cmd = (uint16_t)Command::PublicKey;
      memcpy(buff, &cmd, sizeof(Command));
      sendPlainMessage(Command::RequestData, buff, sizeof(Command));
      nukiPairingResultState = PairingState::RecRemPubKey;
    }
    case PairingState::RecRemPubKey: {
      if (isCharArrayNotEmpty(remotePublicKey, sizeof(remotePublicKey))) {
        nukiPairingResultState = PairingState::SendPubKey;
      }
      break;
    }
    case PairingState::SendPubKey: {
      if (debugNukiConnect) {
        logMessage("##################### SEND CLIENT PUBLIC KEY #########################");
      }
      sendPlainMessage(Command::PublicKey, myPublicKey, sizeof(myPublicKey));
      nukiPairingResultState = PairingState::GenKeyPair;
    }
    case PairingState::GenKeyPair: {
      if (debugNukiConnect) {
        logMessage("##################### CALCULATE DH SHARED KEY s #########################");
      }
      unsigned char sharedKeyS[32] = {0x00};
      if (!keyAgreement(sharedKeyS, myPrivateKey, remotePublicKey)) {
        logMessage("Key agreement failed", 2);
        nukiPairingResultState = PairingState::Timeout;
        break;
      }
      printBuffer(sharedKeyS, sizeof(sharedKeyS), false, "Shared key s", debugNukiHexData, logger);

      if (debugNukiConnect) {
        logMessage("##################### DERIVE LONG TERM SHARED SECRET KEY k #########################");
      }
      unsigned char in[16];
      memset(in, 0, 16);
      unsigned char sigma[] = "expand 32-byte k";
      crypto_core_hsalsa20(secretKeyK, in, sharedKeyS, sigma);
      printBuffer(secretKeyK, sizeof(secretKeyK), false, "Secret key k", debugNukiHexData, logger);
      nukiPairingResultState = PairingState::CalculateAuth;
    }
    case PairingState::CalculateAuth: {
      if (isCharArrayNotEmpty(challengeNonceK, sizeof(challengeNonceK))) {
        if (debugNukiConnect) {
          logMessage("##################### CALCULATE/VERIFY AUTHENTICATOR #########################");
        }
        //concatenate local public key, remote public key and receive challenge data
        unsigned char hmacPayload[96];
        memcpy(&hmacPayload[0], myPublicKey, sizeof(myPublicKey));
        memcpy(&hmacPayload[32], remotePublicKey, sizeof(remotePublicKey));
        memcpy(&hmacPayload[64], challengeNonceK, sizeof(challengeNonceK));
        printBuffer((byte*)hmacPayload, sizeof(hmacPayload), false, "Concatenated data r", debugNukiHexData, logger);
        crypto_auth_hmacsha256(authenticator, hmacPayload, sizeof(hmacPayload), secretKeyK);
        printBuffer(authenticator, sizeof(authenticator), false, "HMAC 256 result", debugNukiHexData, logger);
        memset(challengeNonceK, 0, sizeof(challengeNonceK));
        nukiPairingResultState = PairingState::SendAuth;
      }
      break;
    }
    case PairingState::SendAuth: {
      if (debugNukiConnect) {
        logMessage("##################### SEND AUTHENTICATOR #########################");
      }
      sendPlainMessage(Command::AuthorizationAuthenticator, authenticator, sizeof(authenticator));
      ultraAuthInfoCommandReceived = false;
      nukiPairingResultState = PairingState::SendAuthData;
    }
    case PairingState::SendAuthData: {
      if (isLockUltra()) {
        if (ultraAuthInfoCommandReceived) {
          ultraAuthInfoCommandReceived = false;

          if (debugNukiConnect) {
            logMessage("##################### SEND AUTHORIZATION DATA (ULTRA) #########################");
          }

          unsigned char authorizationDataId[4] = {};
          unsigned char authorizationDataName[32] = {};
          authorizationDataId[0] = (deviceId >> (8 * 0)) & 0xff;
          authorizationDataId[1] = (deviceId >> (8 * 1)) & 0xff;
          authorizationDataId[2] = (deviceId >> (8 * 2)) & 0xff;
          authorizationDataId[3] = (deviceId >> (8 * 3)) & 0xff;
          memcpy(authorizationDataName, deviceName.c_str(), deviceName.size());

          //compose and send message
          unsigned char authorizationDataMessage[40];
          memcpy(&authorizationDataMessage[0], authorizationDataId, sizeof(authorizationDataId));
          memcpy(&authorizationDataMessage[4], authorizationDataName, sizeof(authorizationDataName));
          memcpy(&authorizationDataMessage[36], &ultraPinCode, 4);

          encryptPairing = true;
          sendEncryptedMessage(Command::AuthorizationData, authorizationDataMessage, sizeof(authorizationDataMessage));
          nukiPairingResultState = PairingState::RecStatus;
        }
      } else {
        if (isCharArrayNotEmpty(challengeNonceK, sizeof(challengeNonceK))) {
          if (debugNukiConnect) {
            logMessage("##################### SEND AUTHORIZATION DATA #########################");
          }
          unsigned char authorizationData[101] = {};
          unsigned char authorizationDataIdType[1] = {(unsigned char)authorizationIdType };
          unsigned char authorizationDataId[4] = {};
          unsigned char authorizationDataName[32] = {};
          unsigned char authorizationDataNonce[32] = {};
          authorizationDataId[0] = (deviceId >> (8 * 0)) & 0xff;
          authorizationDataId[1] = (deviceId >> (8 * 1)) & 0xff;
          authorizationDataId[2] = (deviceId >> (8 * 2)) & 0xff;
          authorizationDataId[3] = (deviceId >> (8 * 3)) & 0xff;
          memcpy(authorizationDataName, deviceName.c_str(), deviceName.size());
          generateNonce(authorizationDataNonce, sizeof(authorizationDataNonce), debugNukiHexData);

          //calculate authenticator of message to send
          memcpy(&authorizationData[0], authorizationDataIdType, sizeof(authorizationDataIdType));
          memcpy(&authorizationData[1], authorizationDataId, sizeof(authorizationDataId));
          memcpy(&authorizationData[5], authorizationDataName, sizeof(authorizationDataName));
          memcpy(&authorizationData[37], authorizationDataNonce, sizeof(authorizationDataNonce));
          memcpy(&authorizationData[69], challengeNonceK, sizeof(challengeNonceK));
          crypto_auth_hmacsha256(authenticator, authorizationData, sizeof(authorizationData), secretKeyK);

          //compose and send message
          unsigned char authorizationDataMessage[101];
          memcpy(&authorizationDataMessage[0], authenticator, sizeof(authenticator));
          memcpy(&authorizationDataMessage[32], authorizationDataIdType, sizeof(authorizationDataIdType));
          memcpy(&authorizationDataMessage[33], authorizationDataId, sizeof(authorizationDataId));
          memcpy(&authorizationDataMessage[37], authorizationDataName, sizeof(authorizationDataName));
          memcpy(&authorizationDataMessage[69], authorizationDataNonce, sizeof(authorizationDataNonce));

          memset(challengeNonceK, 0, sizeof(challengeNonceK));
          sendPlainMessage(Command::AuthorizationData, authorizationDataMessage, sizeof(authorizationDataMessage));
          nukiPairingResultState = PairingState::SendAuthIdConf;
        }
      }
      break;
    }
    case PairingState::SendAuthIdConf: {
      if (isCharArrayNotEmpty(authorizationId, sizeof(authorizationId))) {
        if (debugNukiConnect) {
          logMessage("##################### SEND AUTHORIZATION ID confirmation #########################");
        }
        unsigned char confirmationData[36] = {};

        //calculate authenticator of message to send
        memcpy(&confirmationData[0], authorizationId, sizeof(authorizationId));
        memcpy(&confirmationData[4], challengeNonceK, sizeof(challengeNonceK));
        crypto_auth_hmacsha256(authenticator, confirmationData, sizeof(confirmationData), secretKeyK);

        //compose and send message
        unsigned char confirmationDataMessage[36];
        memcpy(&confirmationDataMessage[0], authenticator, sizeof(authenticator));
        memcpy(&confirmationDataMessage[32], authorizationId, sizeof(authorizationId));
        sendPlainMessage(Command::AuthorizationIdConfirmation, confirmationDataMessage, sizeof(confirmationDataMessage));
        nukiPairingResultState = PairingState::RecStatus;
      }
      break;
    }
    case PairingState::RecStatus: {
      if (receivedStatus == 0) {
        if (debugNukiConnect) {
          logMessage("####################### PAIRING DONE ###############################################");
        }
        nukiPairingResultState = PairingState::Success;
      }
      break;
    }
    default: {
      logMessage("Unknown pairing status", 1);
      nukiPairingResultState = PairingState::Timeout;
    }
  }

  #ifndef NUKI_64BIT_TIME
  if (millis() - timeNow > PAIRING_TIMEOUT) {
  #else
  if ((esp_timer_get_time() / 1000) - timeNow > PAIRING_TIMEOUT) {
  #endif
    logMessage("Pairing timeout", 2);
    nukiPairingResultState = PairingState::Timeout;
  }

  return nukiPairingResultState;
}

bool NukiBle::sendEncryptedMessage(Command commandIdentifier, const unsigned char* payload, const uint8_t payloadLen) {
  /*
  #     ADDITIONAL DATA (not encr)      #                    PLAIN DATA (encr)                             #
  #  nonce  # auth identifier # msg len # authorization identifier # command identifier # payload #  crc   #
  # 24 byte #    4 byte       # 2 byte  #      4 byte              #       2 byte       #  n byte # 2 byte #
  */

  if (!challengePrefetchSending && commandIdentifier != Command::RequestData) {
    // The challenge is used up by the command that takes it. A read in between leaves it valid.
    challengePrefetch = ChallengePrefetch::None;
  }

  //compose plain data
  unsigned char plainData[6 + payloadLen];
  unsigned char plainDataWithCrc[8 + payloadLen];
  memset(plainData, 0, sizeof(plainData));
  memset(plainDataWithCrc, 0, sizeof(plainDataWithCrc));

  if(encryptPairing) {
    plainData[0] = (deviceId >> (8 * 0)) & 0xff;
    plainData[1] = (deviceId >> (8 * 1)) & 0xff;
    plainData[2] = (deviceId >> (8 * 2)) & 0xff;
    plainData[3] = (deviceId >> (8 * 3)) & 0xff;
  } else {
    memcpy(&plainData[0], &authorizationId, sizeof(authorizationId));
  }
  memcpy(&plainData[4], &commandIdentifier, sizeof(commandIdentifier));
  memcpy(&plainData[6], payload, payloadLen);

  //get crc over plain data
  uint16_t dataCrc = calculateCrc((uint8_t*)plainData, 0, sizeof(plainData));

  memcpy(&plainDataWithCrc[0], &plainData, sizeof(plainData));
  memcpy(&plainDataWithCrc[sizeof(plainData)], &dataCrc, sizeof(dataCrc));

  if (debugNukiHexData) {
    logMessageVar("payloadlen: %d", payloadLen);
    logMessageVar("sizeof(plainData): %d", sizeof(plainData));
    logMessageVar("CRC: %0.2x", dataCrc);
  }
  printBuffer((byte*)plainDataWithCrc, sizeof(plainDataWithCrc), false, "Plain data with CRC: ", debugNukiHexData, logger);

  //compose additional data
  unsigned char additionalData[30] = {};
  generateNonce(sentNonce, sizeof(sentNonce), debugNukiHexData);

  memcpy(&additionalData[0], sentNonce, sizeof(sentNonce));

  if(encryptPairing) {
    additionalData[24] = (deviceId >> (8 * 0)) & 0xff;
    additionalData[25] = (deviceId >> (8 * 1)) & 0xff;
    additionalData[26] = (deviceId >> (8 * 2)) & 0xff;
    additionalData[27] = (deviceId >> (8 * 3)) & 0xff;
  } else {
    memcpy(&additionalData[24], authorizationId, sizeof(authorizationId));
  }

  //Encrypt plain data
  unsigned char plainDataEncr[ sizeof(plainDataWithCrc) + crypto_secretbox_MACBYTES];
  memset(plainDataEncr, 0, sizeof(plainDataEncr));
  int encrMsgLen = encode(plainDataEncr, plainDataWithCrc, sizeof(plainDataWithCrc), sentNonce, secretKeyK, logger);

  if (encrMsgLen >= 0) {
    int16_t length = sizeof(plainDataEncr);
    memcpy(&additionalData[28], &length, 2);

    printBuffer((byte*)additionalData, 30, false, "Additional data: ", debugNukiHexData, logger);
    printBuffer((byte*)secretKeyK, sizeof(secretKeyK), false, "Encryption key (secretKey): ", debugNukiHexData, logger);
    printBuffer((byte*)plainDataEncr, sizeof(plainDataEncr), false, "Plain data encrypted: ", debugNukiHexData, logger);

    //compose complete message
    unsigned char dataToSend[sizeof(additionalData) + sizeof(plainDataEncr)];
    memset(dataToSend, 0, sizeof(dataToSend));
    memcpy(&dataToSend[0], additionalData, sizeof(additionalData));
    memcpy(&dataToSend[30], plainDataEncr, sizeof(plainDataEncr));

    if(encryptPairing) {
      if (connectBle(bleAddress, true)) {
        printBuffer((byte*)dataToSend, sizeof(dataToSend), false, "Sending encrypted pairing message", debugNukiHexData, logger);
        encryptPairing = false;
        recieveEncrypted = true;
        return pGdioCharacteristic->writeValue((uint8_t*)dataToSend, sizeof(dataToSend), true);
      } else {
        logMessage("Send encr msg failed due to unable to connect", 2);
      }
    } else {
      if (connectBle(bleAddress, false)) {
        printBuffer((byte*)dataToSend, sizeof(dataToSend), false, "Sending encrypted message", debugNukiHexData, logger);
        return pUsdioCharacteristic->writeValue((uint8_t*)dataToSend, sizeof(dataToSend), true);
      } else {
        logMessage("Send encr msg failed due to unable to connect", 2);
      }
    }
  } else {
    logMessage("Send msg failed due to encryption fail", 2);
  }
  return false;
}

bool NukiBle::sendPlainMessage(Command commandIdentifier, const unsigned char* payload, const uint8_t payloadLen) {
  /*
  #                PLAIN DATA                   #
  #command identifier  #   payload   #   crc    #
  #      2 byte        #   n byte    #  2 byte  #
  */

  //compose data
  char dataToSend[200];
  memcpy(&dataToSend, &commandIdentifier, sizeof(commandIdentifier));
  memcpy(&dataToSend[2], payload, payloadLen);
  uint16_t dataCrc = calculateCrc((uint8_t*)dataToSend, 0, payloadLen + 2);

  memcpy(&dataToSend[2 + payloadLen], &dataCrc, sizeof(dataCrc));
  printBuffer((byte*)dataToSend, payloadLen + 4, false, "Sending plain message", debugNukiHexData, logger);
  if (debugNukiHexData) {
    if (logger == nullptr) {
      log_d("Command identifier: %02x, CRC: %04x", (unsigned int)commandIdentifier, dataCrc);
    }
    else
    {
      logger->printf("Command identifier: %02x, CRC: %04x\r\n", (unsigned int)commandIdentifier, dataCrc);
    }
  }

  if (connectBle(bleAddress, true)) {
    return pGdioCharacteristic->writeValue((uint8_t*)dataToSend, payloadLen + 4, true);
  } else {
    logMessage("Send plain msg failed due to unable to connect", 2);
  }
  return false;
}

bool NukiBle::registerOnGdioChar() {
  // Obtain a reference to the KeyTurner Pairing service
  if (pKeyturnerPairingService == nullptr) {
    if (isLockUltra()) {
      pKeyturnerPairingService = pClient->getService(pairingServiceUltraUUID);
    } else {
      pKeyturnerPairingService = pClient->getService(pairingServiceUUID);
    }
    if (pKeyturnerPairingService != nullptr) {
      if (pGdioCharacteristic == nullptr) {
        //Obtain reference to GDIO char
        if (isLockUltra()) {
          pGdioCharacteristic = pKeyturnerPairingService->getCharacteristic(gdioUltraUUID);
        } else {
          pGdioCharacteristic = pKeyturnerPairingService->getCharacteristic(gdioUUID);
        }
      }
    }
  }

  if (pKeyturnerPairingService != nullptr) {
    if (pGdioCharacteristic != nullptr) {
      if (pGdioCharacteristic->canIndicate()) {
        if(!pGdioCharacteristic->subscribe(false, callback, true)) {
          logMessage("Unable to subscribe to GDIO characteristic", 2);
          refreshServices = true;
          disconnect();
          return false;
        }
        if (debugNukiCommunication) {
          logMessage("GDIO characteristic registered");
        }
        delay(100);
        return true;
      } else {
        if (debugNukiCommunication) {
          logMessage("GDIO characteristic canIndicate false, stop connecting");
        }
        refreshServices = true;
        disconnect();
        return false;
      }
    } else {
      logMessage("Unable to get GDIO characteristic", 2);
      refreshServices = true;
      disconnect();
      return false;
    }
  } else {
    logMessage("Unable to get keyturner pairing service", 2);
    refreshServices = true;
    disconnect();
    return false;
  }
  return false;
}

bool NukiBle::registerOnUsdioChar() {
  // Obtain a reference to the KeyTurner service
  if (pKeyturnerDataService == nullptr) {
    pKeyturnerDataService = pClient->getService(deviceServiceUUID);
    if (pKeyturnerDataService != nullptr) {
      if (pUsdioCharacteristic == nullptr) {
        //Obtain reference to GDIO char
        pUsdioCharacteristic = pKeyturnerDataService->getCharacteristic(userDataUUID);
      }
    }
  }

  if (pKeyturnerDataService != nullptr) {
    if (pUsdioCharacteristic != nullptr) {
      if (pUsdioCharacteristic->canIndicate()) {
        if(!pUsdioCharacteristic->subscribe(false, callback, true)) {
          logMessage("Unable to subscribe to USDIO characteristic", 2);
          refreshServices = true;
          disconnect();
          return false;
        }
        if (debugNukiCommunication) {
          logMessage("USDIO characteristic registered");
        }
        delay(100);
        return true;
      } else {
        if (debugNukiCommunication) {
          logMessage("USDIO characteristic canIndicate false, stop connecting");
        }
        refreshServices = true;
        disconnect();
        return false;
      }
    } else {
      logMessage("Unable to get USDIO characteristic", 2);
      refreshServices = true;
      disconnect();
      return false;
    }
  } else {
    logMessage("Unable to get keyturner data service", 2);
    refreshServices = true;
    disconnect();
    return false;
  }

  return false;
}

void NukiBle::notifyCallback(BLERemoteCharacteristic* pBLERemoteCharacteristic, uint8_t* recData, size_t length, bool isNotify) {
  // This runs on the Bluetooth host task, and the device sends its next message only after
  // this one is confirmed: a wait here is a wait for every message of every command and of
  // every entry of a list. Kept only while pairing, where it has always been and which cannot
  // be tried without a device in pairing mode.
  if (!isPaired) {
    delay(100);
  }

  #ifndef NUKI_64BIT_TIME
  lastHeartbeat = millis();
  #else
  lastHeartbeat = (esp_timer_get_time() / 1000);
  #endif
  if (debugNukiCommunication) {
    if (logger == nullptr) {
      log_d("Notify callback for characteristic: %s of length: %d", pBLERemoteCharacteristic->getUUID().toString().c_str(), length);
    }
    else
    {
      logger->printf("Notify callback for characteristic: %s of length: %d\r\n", pBLERemoteCharacteristic->getUUID().toString().c_str(), length);
    }
  }

  printBuffer((byte*)recData, length, false, "Received data", debugNukiHexData, logger);

  if (pBLERemoteCharacteristic->getUUID() == gdioUUID || (pBLERemoteCharacteristic->getUUID() == gdioUltraUUID && (!recieveEncrypted || length < 24))) {
    //handle not encrypted msg
    unsigned char plainData[200] = {0};
    if (length < 5 || length - 4 > sizeof(plainData)) {
      logMessageVar("Dropping unencrypted message with invalid length %d", (unsigned int)length, 2);
      return;
    }
    uint16_t returnCode = ((uint16_t)recData[1] << 8) | recData[0];
    bool crcOk = crcValid(recData, length, debugNukiCommunication, logger);
    if (crcOk) {
      memcpy(plainData, &recData[2], length - 4);
      handleReturnMessage((Command)returnCode, plainData, length - 4);
    }
    crcCheckOke = crcOk && !payloadRejected;
    payloadRejected = false;
  } else if (pBLERemoteCharacteristic->getUUID() == userDataUUID || (pBLERemoteCharacteristic->getUUID() == gdioUltraUUID && recieveEncrypted)) {
    //handle encrypted msg
    const size_t headerLen = crypto_secretbox_NONCEBYTES + 6;
    unsigned char encrData[256];
    unsigned char decrData[sizeof(encrData) - crypto_secretbox_MACBYTES] = {0};
    if (length < headerLen + crypto_secretbox_MACBYTES + 8) {
      logMessageVar("Dropping encrypted message with invalid length %d", (unsigned int)length, 2);
      return;
    }
    unsigned char recNonce[crypto_secretbox_NONCEBYTES];
    unsigned char recAuthorizationId[4];
    uint16_t encrMsgLen = 0;
    memcpy(recNonce, &recData[0], crypto_secretbox_NONCEBYTES);
    memcpy(recAuthorizationId, &recData[crypto_secretbox_NONCEBYTES], 4);
    memcpy(&encrMsgLen, &recData[crypto_secretbox_NONCEBYTES + 4], 2);
    if (encrMsgLen < crypto_secretbox_MACBYTES + 8 || encrMsgLen > length - headerLen || encrMsgLen > sizeof(encrData)) {
      logMessageVar("Dropping encrypted message with invalid payload length %d", (unsigned int)encrMsgLen, 2);
      return;
    }
    memcpy(encrData, &recData[headerLen], encrMsgLen);
    const uint16_t decrLen = encrMsgLen - crypto_secretbox_MACBYTES;
    if (decode(decrData, encrData, encrMsgLen, recNonce, secretKeyK, logger) < 0) {
      logMessage("Dropping encrypted message that failed authentication", 2);
      return;
    }
    if (pBLERemoteCharacteristic->getUUID() == gdioUltraUUID) {
      recieveEncrypted = false;
    }

    if (debugNukiCommunication) {
      logMessageVar("Received encrypted msg, len: %d", encrMsgLen);
    }
    printBuffer(recNonce, sizeof(recNonce), false, "received nonce", debugNukiHexData, logger);
    printBuffer(recAuthorizationId, sizeof(recAuthorizationId), false, "Received AuthorizationId", debugNukiHexData, logger);
    printBuffer(encrData, encrMsgLen, false, "Rec encrypted data", debugNukiHexData, logger);
    printBuffer(decrData, decrLen, false, "Decrypted data", debugNukiHexData, logger);

    bool crcOk = crcValid(decrData, decrLen, debugNukiCommunication, logger);
    if (crcOk) {
      uint16_t returnCode = 0;
      memcpy(&returnCode, &decrData[4], 2);
      handleReturnMessage((Command)returnCode, &decrData[6], decrLen - 8);
    }
    crcCheckOke = crcOk && !payloadRejected;
    payloadRejected = false;
  }
  if (responseSignal != nullptr) {
    xSemaphoreGive(responseSignal);
  }
}

uint16_t NukiBle::getLastKeypadCodeId() {
  return lastKeypadCodeId;
}

void NukiBle::setChallengePrefetch(bool enable) {
  challengePrefetchEnabled = enable;
  if (!enable) {
    challengePrefetch = ChallengePrefetch::None;
  }
}

bool NukiBle::challengePrefetchActive() const {
  return challengePrefetchEnabled && challengePrefetchStrikes < 2;
}

bool NukiBle::isConnected() {
  return pClient != nullptr && !connecting && !disconnecting && pClient->isConnected();
}

void NukiBle::holdConnection() {
  if (isConnected()) {
    extendDisconnectTimeout();
  }
}

void NukiBle::prefetchChallenge(bool refresh) {
  if (nukiCommandState != CommandState::Idle) {
    return;
  }
  const int64_t now = esp_timer_get_time() / 1000;
  if (challengePrefetch == ChallengePrefetch::Sent && now - challengePrefetchAt < 500) {
    return;
  }
  if (challengePrefetch == ChallengePrefetch::Ready && !refresh) {
    return;
  }
  // The mark of the challenge this one replaces must not be taken for its arrival
  lastMsgCodeReceived = Command::Empty;
  requestChallengeAhead();
}

void NukiBle::requestChallengeAhead() {
  // Only on a connection that is there: sendEncryptedMessage() would open one
  if (!challengePrefetchActive() || !isPaired || !isConnected()) {
    return;
  }
  unsigned char payload[sizeof(Command)] = {0x04, 0x00};  // challenge
  // Marked as on its way before it goes out: the write waits for the device, and the answer
  // (or the end of the connection) may be handled before it returns
  challengePrefetchAt = esp_timer_get_time() / 1000;
  challengePrefetch = ChallengePrefetch::Sent;
  challengePrefetchSending = true;
  const bool sent = sendEncryptedMessage(Command::RequestData, payload, sizeof(Command));
  challengePrefetchSending = false;
  if (!sent) {
    challengePrefetch = ChallengePrefetch::None;
  }
}

bool NukiBle::keepAlive() {
  if (!isPaired || !isConnected() || nukiCommandState != CommandState::Idle) {
    return false;
  }
  extendDisconnectTimeout();
  if (challengePrefetchActive()) {
    prefetchChallenge(true);
    return true;
  }
  // The smallest exchange there is, a challenge nobody uses. Its answer is waited for here:
  // arriving behind the challenge request of a command it would be taken for that one's.
  unsigned char payload[sizeof(Command)] = {0x04, 0x00};
  lastMsgCodeReceived = Command::Empty;
  challengePrefetchSending = true;
  const bool sent = sendEncryptedMessage(Command::RequestData, payload, sizeof(Command));
  challengePrefetchSending = false;
  if (!sent) {
    return false;
  }
  const int64_t started = esp_timer_get_time() / 1000;
  while (lastMsgCodeReceived != Command::Challenge && (esp_timer_get_time() / 1000) - started < 500) {
    if (responseSignal != nullptr) {
      xSemaphoreTake(responseSignal, pdMS_TO_TICKS(10));
    } else {
      delay(10);
    }
  }
  const bool answered = lastMsgCodeReceived == Command::Challenge;
  lastMsgCodeReceived = Command::Empty;
  return answered;
}

void NukiBle::afterRefusal() {
  switch (errorCode) {
    case 0x20: // not authorized
    case 0x21: // bad pin
    case 0x22: // bad nonce
    case 0xFD: // bad crc
    case 0xFE: // bad length
    case 0xFF: // unknown
      disconnect();
      break;
    default:
      linkOkAfterFailure = true;
      break;
  }
}

bool NukiBle::payloadLongEnough(uint16_t dataLen, size_t needed, const char* what) {
  if (dataLen >= needed) {
    return true;
  }
  logMessageVar("Dropping %s message with too short payload", what, 2);
  payloadRejected = true;
  return false;
}

bool NukiBle::copyPayload(void* dst, size_t dstSize, size_t minLen, const unsigned char* data, uint16_t dataLen, const char* what) {
  if (!payloadLongEnough(dataLen, minLen, what)) {
    return false;
  }
  memset(dst, 0, dstSize);
  memcpy(dst, data, dataLen < dstSize ? dataLen : dstSize);
  return true;
}

void NukiBle::handleReturnMessage(Command returnCode, unsigned char* data, uint16_t dataLen) {
  switch (returnCode) {
    case Command::RequestData : {
      if (debugNukiCommunication) {
        logMessage("requestData");
      }
      break;
    }
    case Command::PublicKey : {
      if (!payloadLongEnough(dataLen, 32, "publicKey")) {
        break;
      }
      memcpy(remotePublicKey, data, 32);
      printBuffer(remotePublicKey, sizeof(remotePublicKey), false,  "Remote public key", debugNukiHexData, logger);
      break;
    }
    case Command::Challenge : {
      if (!payloadLongEnough(dataLen, 32, "challenge")) {
        break;
      }
      memcpy(challengeNonceK, data, 32);
      if (challengePrefetch == ChallengePrefetch::Sent) {
        challengePrefetch = ChallengePrefetch::Ready;
      }
      printBuffer((byte*)data, dataLen, false, "Challenge", debugNukiHexData, logger);
      break;
    }
    case Command::AuthorizationAuthenticator : {
      printBuffer((byte*)data, dataLen, false, "authorizationAuthenticator", debugNukiHexData, logger);
      break;
    }
    case Command::AuthorizationData : {
      printBuffer((byte*)data, dataLen, false, "authorizationData", debugNukiHexData, logger);
      break;
    }
    case Command::AuthorizationId : {
      if (!payloadLongEnough(dataLen, isLockUltra() ? 20 : 84, "authorizationId")) {
        break;
      }
      unsigned char lockId[16];
      printBuffer((byte*)data, dataLen, false, "authorizationId data", debugNukiHexData, logger);
      if (isLockUltra()) {
        memcpy(authorizationId, &data[0], 4);
        memcpy(lockId, &data[4], sizeof(lockId));
        receivedStatus = 0;
      } else {
        memcpy(authorizationId, &data[32], 4);
        memcpy(lockId, &data[36], sizeof(lockId));
        memcpy(challengeNonceK, &data[52], sizeof(challengeNonceK));
      }
      printBuffer(authorizationId, sizeof(authorizationId), false, AUTH_ID_STORE_NAME, debugNukiHexData, logger);
      printBuffer(lockId, sizeof(lockId), false, "lockId", debugNukiHexData, logger);
      break;
    }
    case Command::AuthorizationEntry : {
      printBuffer((byte*)data, dataLen, false, "authorizationEntry", debugNukiHexData, logger);
      AuthorizationEntry authEntry;
      if (!copyPayload(&authEntry, sizeof(authEntry), sizeof(authEntry), data, dataLen, "authorizationEntry")) {
        break;
      }
      listOfAuthorizationEntries.push_back(authEntry);
      if (debugNukiReadableData) {
        NukiLock::logAuthorizationEntry(authEntry, true, logger);
      }
      break;
    }
    case Command::Status : {
      if (!payloadLongEnough(dataLen, 1, "status")) {
        break;
      }
      printBuffer((byte*)data, dataLen, false, "status", debugNukiHexData, logger);
      receivedStatus = data[0];
      if (receivedStatus == 0) {
        statusCompleteSeen = true;
      } else if (receivedStatus == 1) {
        statusAcceptedSeen = true;
      }
      if (debugNukiCommunication) {
        if (receivedStatus == 0) {
          logMessage("command COMPLETE");
        } else if (receivedStatus == 1) {
          logMessage("command ACCEPTED");
        }
      }
      break;
    }
    case Command::OpeningsClosingsSummary : {
      printBuffer((byte*)data, dataLen, false, "openingsClosingsSummary", debugNukiHexData, logger);
      logMessage("NOT IMPLEMENTED ONLY FOR NUKI v1", 2); //command is not available on Nuki v2 (only on Nuki v1)
      break;
    }
    case Command::ErrorReport : {
      if (!payloadLongEnough(dataLen, 3, "errorReport")) {
        break;
      }
      if (logger == nullptr) {
        log_e("Error: %02x for command: %02x:%02x", data[0], data[2], data[1]);
      }
      else
      {
        logger->printf("Error: %02x for command: %02x:%02x\r\n", data[0], data[2], data[1]);
      }
      memcpy(&errorCode, &data[0], sizeof(errorCode));
      errorReportSeen = true;
      logErrorCode(data[0]);
      if ((uint8_t)data[0] == (uint8_t)0x21) {
        if (eventHandler) {
          eventHandler->notify(EventType::ERROR_BAD_PIN);
        }
      }
      break;
    }
    case Command::AuthorizationIdConfirmation : {
      printBuffer((byte*)data, dataLen, false, "authorizationIdConfirmation", debugNukiHexData, logger);
      break;
    }
    case Command::AuthorizationIdInvite : {
      printBuffer((byte*)data, dataLen, false, "authorizationIdInvite", debugNukiHexData, logger);
      break;
    }
    case Command::AuthorizationInfo : {
      printBuffer((byte*)data, dataLen, false, "authorizationInfo", debugNukiHexData, logger);
      ultraAuthInfoCommandReceived = true;
      break;
    }
    case Command::AuthorizationEntryCount : {
      if (!payloadLongEnough(dataLen, 2, "authorizationEntryCount")) {
        break;
      }
      printBuffer((byte*)data, dataLen, false, "authorizationEntryCount", debugNukiHexData, logger);
      uint16_t count = 0;
      memcpy(&count, data, 2);
      logMessageVar("authorizationEntryCount: %d", count);
      break;
    }
    case Command::LogEntryCount : {
      if (!payloadLongEnough(dataLen, 3, "logEntryCount")) {
        break;
      }
      memcpy(&loggingEnabled, data, sizeof(loggingEnabled));
      memcpy(&logEntryCount, &data[1], sizeof(logEntryCount));
      if (debugNukiReadableData) {
        if (logger == nullptr) {
          log_d("Logging enabled: %d, total nr of log entries: %d", loggingEnabled, logEntryCount);
        }
        else
        {
          logger->printf("Logging enabled: %d, total nr of log entries: %d\r\n", loggingEnabled, logEntryCount);
        }
      }
      printBuffer((byte*)data, dataLen, false, "logEntryCount", debugNukiHexData, logger);
      break;
    }
    case Command::TimeControlEntryCount : {
      printBuffer((byte*)data, dataLen, false, "timeControlEntryCount", debugNukiHexData, logger);
      break;
    }
    case Command::KeypadCodeId : {
      if (dataLen >= 2) {
        memcpy(&lastKeypadCodeId, data, 2);
      }
      printBuffer((byte*)data, dataLen, false, "keypadCodeId", debugNukiHexData, logger);
      break;
    }
    case Command::KeypadCodeCount : {
      if (!payloadLongEnough(dataLen, 2, "keypadCodeCount")) {
        break;
      }
      memcpy(&nrOfKeypadCodes, data, 2);
      keypadCodeCountReceived = true;
      printBuffer((byte*)data, dataLen, false, "keypadCodeCount", debugNukiHexData, logger);
      if (debugNukiReadableData) {
        uint16_t count = 0;
        memcpy(&count, data, 2);
        logMessageVar("keyPadCodeCount: %d", count);
      }

      break;
    }
    case Command::AccessoryInfo : {
      // copyPayload zeroes the rest: older firmware sends a shorter record, without the event tail.
      if (!copyPayload(&accessoryInfo, sizeof(accessoryInfo), 1, data, dataLen, "accessoryInfo")) {
        break;
      }
      accessoryInfoReceived = true;
      if (debugNukiReadableData) {
        NukiLock::logAccessoryInfo(accessoryInfo, true, logger);
      }
      printBuffer((byte*)data, dataLen, false, "accessoryInfo", debugNukiHexData, logger);
      break;
    }
    case Command::Keypad2Config : {
      // The fields older firmware leaves out keep their "not sent" value.
      Keypad2Config received;
      if (!payloadLongEnough(dataLen, 5, "keypad2Config")) {
        break;
      }
      memcpy(&received, data, dataLen < sizeof(received) ? dataLen : sizeof(received));
      keypad2Config = received;
      keypad2ConfigReceived = true;
      if (debugNukiReadableData) {
        NukiLock::logKeypad2Config(keypad2Config, true, logger);
      }
      printBuffer((byte*)data, dataLen, false, "keypad2Config", debugNukiHexData, logger);
      break;
    }
    case Command::FingerprintEntry : {
      FingerprintEntry fingerprintEntry;
      if (!copyPayload(&fingerprintEntry, sizeof(fingerprintEntry), 1, data, dataLen, "fingerprintEntry")) {
        break;
      }
      listOfFingerprintEntries.push_back(fingerprintEntry);

      printBuffer((byte*)data, dataLen, false, "fingerprintEntry", debugNukiHexData, logger);
      if (debugNukiReadableData) {
        NukiLock::logFingerprintEntry(fingerprintEntry, true, logger);
      }
      break;
    }
    case Command::KeypadCode : {
      KeypadEntry keypadEntry;
      if (!copyPayload(&keypadEntry, sizeof(keypadEntry), sizeof(keypadEntry), data, dataLen, "keypadCode")) {
        break;
      }
      listOfKeyPadEntries.push_back(keypadEntry);
      nrOfReceivedKeypadCodes++;

      printBuffer((byte*)data, dataLen, false, "keypadCode", debugNukiHexData, logger);
      if (debugNukiReadableData) {
        NukiLock::logKeypadEntry(keypadEntry, true, logger);
      }
      break;
    }
    case Command::KeypadAction : {
      printBuffer((byte*)data, dataLen, false, "keypadAction", debugNukiHexData, logger);
      break;
    }
    default:
      logMessageVar("UNKNOWN RETURN COMMAND: %04x", (unsigned int)returnCode, 1);
      printBuffer((byte*)data, dataLen, false, "Unknown command", debugNukiHexData, logger);
  }
}

void NukiBle::onConnect(BLEClient*) {
  extendDisconnectTimeout();
  if (debugNukiConnect) {
    logMessage("BLE connected");
  }
};

#ifdef NUKI_USE_LATEST_NIMBLE
void NukiBle::onDisconnect(BLEClient*, int reason)
#else
void NukiBle::onDisconnect(BLEClient*)
#endif
{
  countDisconnects = 0;
  challengePrefetch = ChallengePrefetch::None;
  if (debugNukiConnect) {
    logMessage("BLE disconnected");
  }
};

void NukiBle::setEventHandler(SmartlockEventHandler* handler) {
  eventHandler = handler;
}

const bool NukiBle::isPairedWithLock() const {
  return isPaired;
};

const bool NukiBle::isLockUltra() const {
  return smartLockUltra;
};

int NukiBle::getRssi() const {
  return rssi;
}

#ifndef NUKI_64BIT_TIME
unsigned long NukiBle::getLastReceivedBeaconTs() const {
#else
int64_t NukiBle::getLastReceivedBeaconTs() const {
#endif
  return lastReceivedBeaconTs;
}

#ifndef NUKI_64BIT_TIME
unsigned long NukiBle::getLastHeartbeat() {
#else
int64_t NukiBle::getLastHeartbeat() {
#endif
  return lastHeartbeat;
}

const BLEAddress NukiBle::getBleAddress() const {
  return bleAddress;
}

void NukiBle::setDebugConnect(bool enable) {
  debugNukiConnect = enable;
}

void NukiBle::setDebugCommunication(bool enable) {
  debugNukiCommunication = enable;
}

void NukiBle::setDebugReadableData(bool enable) {
  debugNukiReadableData = enable;
}

void NukiBle::setDebugHexData(bool enable) {
  debugNukiHexData = enable;
}

void NukiBle::setDebugCommand(bool enable) {
  debugNukiCommand = enable;
}

void NukiBle::registerLogger(Print* Log) {
  logger = Log;
}

uint8_t NukiBle::getConfigUnknownBytes(unsigned char* dst, uint8_t maxLen) const {
  uint8_t len = configUnknownLen > maxLen ? maxLen : configUnknownLen;
  memcpy(dst, configUnknownBytes, len);
  return len;
}

uint8_t NukiBle::getAdvancedConfigUnknownBytes(unsigned char* dst, uint8_t maxLen) const {
  uint8_t len = advancedConfigUnknownLen > maxLen ? maxLen : advancedConfigUnknownLen;
  memcpy(dst, advancedConfigUnknownBytes, len);
  return len;
}

uint16_t NukiBle::getConfigPayloadLength() const {
  return configPayloadLen;
}

uint16_t NukiBle::getAdvancedConfigPayloadLength() const {
  return advancedConfigPayloadLen;
}

void NukiBle::storeUnknownBytes(unsigned char* dst, uint8_t& dstLen, uint8_t dstSize, const unsigned char* data, uint16_t dataLen, size_t known) {
  dstLen = 0;
  if (dataLen <= known) {
    return;
  }
  size_t extra = dataLen - known;
  dstLen = extra > dstSize ? dstSize : extra;
  memcpy(dst, data + known, dstLen);
}

void NukiBle::logMessage(const char* message, int level) {
  if (logger == nullptr) {
    switch (level) {
      case 1:
        esp_log_write(ESP_LOG_ERROR, "NukiBle", message);
        break;
      case 2:
        esp_log_write(ESP_LOG_WARN, "NukiBle", message);
        break;
      case 3:
        esp_log_write(ESP_LOG_INFO, "NukiBle", message);
        break;
      case 4:
      default:
        esp_log_write(ESP_LOG_DEBUG, "NukiBle", message);
        break;
    }
  }
  else
  {
    logger->println(message);
  }
}

void NukiBle::logMessageVar(const char* message, unsigned int var, int level) {
  if (logger == nullptr) {
    switch (level) {
      case 1:
        esp_log_write(ESP_LOG_ERROR, "NukiBle", message, var);
        break;
      case 2:
        esp_log_write(ESP_LOG_WARN, "NukiBle", message, var);
        break;
      case 3:
        esp_log_write(ESP_LOG_INFO, "NukiBle", message, var);
        break;
      case 4:
      default:
        esp_log_write(ESP_LOG_DEBUG, "NukiBle", message, var);
        break;
    }
  }
  else
  {
    logger->printf(message, var);
    logger->println();
  }
}

void NukiBle::logMessageVar(const char* message, const char* var, int level) {
  if (logger == nullptr) {
    switch (level) {
      case 1:
        esp_log_write(ESP_LOG_ERROR, "NukiBle", message, var);
        break;
      case 2:
        esp_log_write(ESP_LOG_WARN, "NukiBle", message, var);
        break;
      case 3:
        esp_log_write(ESP_LOG_INFO, "NukiBle", message, var);
        break;
      case 4:
      default:
        esp_log_write(ESP_LOG_DEBUG, "NukiBle", message, var);
        break;
    }
  }
  else
  {
    logger->printf(message, var);
    logger->println();
  }
}

} // namespace Nuki