#include <USB.h>
#include <USBMIDI.h>
#include <tusb.h>
#include <BLEDevice.h>
#include <BLEServer.h>
#include <BLEClient.h>
#include <BLEScan.h>
#include <BLEAdvertisedDevice.h>
#include <BLE2902.h>

// BLE MIDI UUIDs
static BLEUUID midiServiceUUID("03b80e5a-ede8-4b33-a751-6ce34ec4c700");
static BLEUUID midiServiceUUID_CME("0000ffd0-0000-1000-8000-00805f9b34fb");
static BLEUUID midiCharUUID("7772e5db-3868-4112-a1a9-f2669d106bf3");

// USB MIDI
USBMIDI usb_midi;

// ---- THREAD-SAFE MIDI MESSAGE QUEUE ----
// Used by WIDI Core path only - dense MPE data must be queued
// and written from main task via tud_midi_packet_write
struct MidiMessage {
  uint8_t status;
  uint8_t data1;
  uint8_t data2;
  uint8_t length;
};

#define MIDI_QUEUE_SIZE 256
QueueHandle_t midiQueue;

uint8_t getCIN(uint8_t status) {
  switch (status & 0xF0) {
    case 0x80: return 0x08;
    case 0x90: return 0x09;
    case 0xA0: return 0x0A;
    case 0xB0: return 0x0B;
    case 0xC0: return 0x0C;
    case 0xD0: return 0x0D;
    case 0xE0: return 0x0E;
    default:   return 0x0F;
  }
}

int midiDataBytes(uint8_t status) {
  switch (status & 0xF0) {
    case 0x80: return 2;
    case 0x90: return 2;
    case 0xA0: return 2;
    case 0xB0: return 2;
    case 0xC0: return 1;
    case 0xD0: return 1;
    case 0xE0: return 2;
    case 0xF0:
      switch (status) {
        case 0xF2: return 2;
        case 0xF3: return 1;
        default:   return 0;
      }
    default: return 0;
  }
}

// ---- BLE MIDI PARSER ----
// WIDI Core path only. Strips BLE MIDI timestamps and queues
// complete MIDI messages for writing from main task.
void parseBLEMIDI(const uint8_t* data, size_t length) {
  if (length < 3) return;

  size_t i = 2;
  uint8_t runningStatus = 0;
  int dataExpected = 0;
  int dataConsumed = 0;
  bool awaitingTimestamp = false;
  uint8_t msgBuf[3] = {0, 0, 0};

  while (i < length) {
    uint8_t b = data[i];

    if (awaitingTimestamp) {
      if (b & 0x80) {
        awaitingTimestamp = false;
        i++;
        continue;
      } else {
        awaitingTimestamp = false;
        dataExpected = midiDataBytes(runningStatus);
        dataConsumed = 0;
        msgBuf[0] = runningStatus;
        msgBuf[1] = 0;
        msgBuf[2] = 0;
      }
    }

    if (b & 0x80) {
      runningStatus = b;
      dataExpected = midiDataBytes(b);
      dataConsumed = 0;
      msgBuf[0] = b;
      msgBuf[1] = 0;
      msgBuf[2] = 0;
      if (dataExpected == 0) {
        MidiMessage msg = {b, 0, 0, 1};
        xQueueSend(midiQueue, &msg, 0);
        awaitingTimestamp = true;
      }
    } else {
      dataConsumed++;
      if (dataConsumed <= 2) {
        msgBuf[dataConsumed] = b;
      }
      if (dataConsumed >= dataExpected) {
        MidiMessage msg;
        msg.status = msgBuf[0];
        msg.data1  = dataExpected >= 1 ? msgBuf[1] : 0;
        msg.data2  = dataExpected >= 2 ? msgBuf[2] : 0;
        msg.length = dataExpected + 1;
        xQueueSend(midiQueue, &msg, 0);
        awaitingTimestamp = true;
        dataConsumed = 0;
        msgBuf[1] = 0;
        msgBuf[2] = 0;
      }
    }
    i++;
  }
}

// Central role state
BLEScan* pBLEScan;
BLEClient* pClient = nullptr;
BLEAdvertisedDevice* targetDevice = nullptr;
bool centralConnected = false;

// Peripheral role state
BLEServer* pServer = nullptr;
BLECharacteristic* pMidiCharacteristic = nullptr;
bool peripheralConnected = false;

// ---- CALLBACK CLASSES ----

class MyServerCallbacks : public BLEServerCallbacks {
  void onConnect(BLEServer* pServer) {
    peripheralConnected = true;
    Serial.println("OXI One connected to us");
  }
  void onDisconnect(BLEServer* pServer) {
    peripheralConnected = false;
    Serial.println("OXI One disconnected - restarting advertising");
    BLEDevice::getAdvertising()->start();
  }
};

class MyClientCallbacks : public BLEClientCallbacks {
  void onConnect(BLEClient* pClient) {
    Serial.println(">>> onConnect fired");
  }
  void onDisconnect(BLEClient* pClient) {
    Serial.println(">>> onDisconnect fired");
    centralConnected = false;
    targetDevice = nullptr;
  }
};

// OXI One: parse BLE MIDI and queue messages, same path as WIDI Core,
// so the queue drain in loop() produces proper USB MIDI packets.
class MidiCharacteristicCallbacks : public BLECharacteristicCallbacks {
  void onWrite(BLECharacteristic* pCharacteristic) {
    String value = pCharacteristic->getValue();
    if (value.length() > 2) {
      parseBLEMIDI((const uint8_t*)value.c_str(), value.length());
    }
  }
};

class MyAdvertisedDeviceCallbacks : public BLEAdvertisedDeviceCallbacks {
  void onResult(BLEAdvertisedDevice advertisedDevice) {
    if (!advertisedDevice.haveServiceUUID()) return;

    BLEUUID foundUUID = advertisedDevice.getServiceUUID();
    bool isMidi = foundUUID.equals(midiServiceUUID) ||
                  foundUUID.equals(midiServiceUUID_CME);

    if (isMidi) {
      String name = advertisedDevice.getName();
      if (name.indexOf("OXI") >= 0) {
        Serial.println("Skipping OXI One (it connects to us instead)");
        return;
      }
      Serial.print("BLE MIDI device found: ");
      Serial.println(advertisedDevice.getName().c_str());
      pBLEScan->stop();
      targetDevice = new BLEAdvertisedDevice(advertisedDevice);
    }
  }
};

// ---- FUNCTIONS ----

void setupPeripheral() {
  Serial.println("Setting up BLE peripheral...");

  pServer = BLEDevice::createServer();
  pServer->setCallbacks(new MyServerCallbacks());

  BLEService* pService = pServer->createService(midiServiceUUID);

  pMidiCharacteristic = pService->createCharacteristic(
    midiCharUUID,
    BLECharacteristic::PROPERTY_READ |
    BLECharacteristic::PROPERTY_WRITE_NR |
    BLECharacteristic::PROPERTY_NOTIFY
  );

  pMidiCharacteristic->setCallbacks(new MidiCharacteristicCallbacks());
  pMidiCharacteristic->addDescriptor(new BLE2902());
  pService->start();

  BLEAdvertising* pAdvertising = BLEDevice::getAdvertising();
  pAdvertising->addServiceUUID(midiServiceUUID);
  pAdvertising->setScanResponse(true);
  pAdvertising->start();

  Serial.println("Advertising as ESP32 MIDI Bridge");
}

void connectToDevice() {
  Serial.print("Attempting connection to: ");
  Serial.println(targetDevice->getName().c_str());
  Serial.print("Address: ");
  Serial.println(targetDevice->getAddress().toString().c_str());

  pClient = BLEDevice::createClient();
  pClient->setClientCallbacks(new MyClientCallbacks());

  bool result = pClient->connect(targetDevice);
  Serial.print("connect() returned: ");
  Serial.println(result ? "true" : "false");

  if (!pClient->isConnected()) {
    Serial.println(">>> FAILED - bailing out");
    targetDevice = nullptr;
    return;
  }

  Serial.println("Connected! Discovering services...");

  BLERemoteService* pService = pClient->getService(midiServiceUUID);
  if (pService == nullptr) {
    Serial.println("Standard UUID not found, trying CME...");
    pService = pClient->getService(midiServiceUUID_CME);
  }

  if (pService == nullptr) {
    Serial.println(">>> NO MIDI SERVICE FOUND");
    pClient->disconnect();
    targetDevice = nullptr;
    return;
  }

  BLERemoteCharacteristic* pCharacteristic = pService->getCharacteristic(midiCharUUID);

  if (pCharacteristic == nullptr) {
    Serial.println(">>> MIDI characteristic not found");
    pClient->disconnect();
    targetDevice = nullptr;
    return;
  }

  // WIDI Core: dense MPE data, queue and write from main task via tud_midi_packet_write
  pCharacteristic->registerForNotify([](BLERemoteCharacteristic* pChar,
                                        uint8_t* pData,
                                        size_t length,
                                        bool isNotify) {
    if (length > 2) {
      parseBLEMIDI(pData, length);
    }
  });

  centralConnected = true;
  Serial.println(">>> Successfully subscribed to WIDI Core!");
}

// ---- MIDI DRAIN TASK ----
// Drains the MIDI queue continuously on its own task so it is never
// blocked by the BLE scan in loop(). Without this, while the bridge is
// scanning (5s scan + 2s delay), MIDI piles up in the queue and only
// flushes when the scan cycle finishes - causing ~7s bursts.
void midiDrainTask(void* arg) {
  for (;;) {
    MidiMessage msg;
    while (xQueueReceive(midiQueue, &msg, 0) == pdTRUE) {
      uint8_t packet[4] = {
        getCIN(msg.status),
        msg.status,
        msg.data1,
        msg.data2
      };
      while (!tud_midi_packet_write(packet)) {
        taskYIELD();
      }
    }
    vTaskDelay(1);
  }
}

// ---- ARDUINO ENTRY POINTS ----

void setup() {
  Serial.begin(115200);

  midiQueue = xQueueCreate(MIDI_QUEUE_SIZE, sizeof(MidiMessage));

  usb_midi.begin();
  USB.begin();
  delay(1000);

  // Start the MIDI drain task on core 1 so it runs independently of
  // the BLE scan loop on core 0
  xTaskCreatePinnedToCore(midiDrainTask, "midiDrain", 4096, NULL, 2, NULL, 1);

  Serial.println("Starting BLE MIDI Bridge...");

  BLEDevice::init("ESP32 MIDI Bridge");

  setupPeripheral();

  pBLEScan = BLEDevice::getScan();
  pBLEScan->setAdvertisedDeviceCallbacks(new MyAdvertisedDeviceCallbacks());
  pBLEScan->setActiveScan(true);
  pBLEScan->setInterval(100);
  pBLEScan->setWindow(99);

  Serial.println("Setup complete");
}

void loop() {
  if (!centralConnected && targetDevice == nullptr) {
    Serial.println("Scanning for WIDI Core...");
    BLEScanResults* foundDevices = pBLEScan->start(5, false);
    pBLEScan->clearResults();
    delay(2000);
  }
  else if (!centralConnected && targetDevice != nullptr) {
    connectToDevice();
  }
  else if (centralConnected) {
    if (!pClient->isConnected()) {
      Serial.println("WIDI Core disconnected - returning to scan");
      centralConnected = false;
      targetDevice = nullptr;
    }
  }
}
