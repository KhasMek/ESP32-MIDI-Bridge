#include "usb/usb_host.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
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

// USB Host globals
static usb_host_client_handle_t client_hdl = NULL;
static usb_device_handle_t dev_hdl = NULL;
static uint8_t bulk_out_ep = 0;
static bool usb_device_ready = false;

// Queue for passing MIDI packets from BLE callbacks to USB task
// Each item is a 4-byte USB MIDI packet
#define USB_MIDI_QUEUE_SIZE 256
static QueueHandle_t usbMidiQueue = NULL;

// Build and enqueue a USB MIDI packet from a MIDI message
void enqueueMidiMessage(uint8_t status, uint8_t d1, uint8_t d2) {
  if (!usb_device_ready) return;
  uint8_t cin = (status >> 4) & 0x0F;
  uint8_t packet[4] = {cin, status, d1, d2};
  xQueueSend(usbMidiQueue, packet, 0);
}

// Transfer callback - just frees the transfer
static void transfer_cb(usb_transfer_t* transfer) {
  usb_host_transfer_free(transfer);
}

// USB client event callback (plain C function, not lambda)
static void client_event_cb(const usb_host_client_event_msg_t* msg, void* arg) {
  if (msg->event == USB_HOST_CLIENT_EVENT_NEW_DEV) {
    Serial.println("USB device connected, opening...");
    esp_err_t err = usb_host_device_open(client_hdl, msg->new_dev.address, &dev_hdl);
    if (err != ESP_OK) {
      Serial.printf("Failed to open device: %d\n", err);
      return;
    }

    // Get config descriptor and find bulk OUT endpoint
    const usb_config_desc_t* config_desc;
    usb_host_get_active_config_descriptor(dev_hdl, &config_desc);

    int offset = 0;
    const uint8_t* desc_bytes = (const uint8_t*)config_desc;
    uint16_t total_len = config_desc->wTotalLength;

    while (offset < total_len) {
      uint8_t desc_len = desc_bytes[offset];
      uint8_t desc_type = desc_bytes[offset + 1];
      if (desc_len == 0) break;

      if (desc_type == USB_B_DESCRIPTOR_TYPE_ENDPOINT) {
        const usb_ep_desc_t* ep = (const usb_ep_desc_t*)(desc_bytes + offset);
        // Bulk OUT endpoint
        if ((ep->bEndpointAddress & 0x80) == 0 &&
            (ep->bmAttributes & 0x03) == USB_TRANSFER_TYPE_BULK) {
          bulk_out_ep = ep->bEndpointAddress;
          Serial.printf("Found bulk OUT endpoint: 0x%02X\n", bulk_out_ep);
        }
      }
      offset += desc_len;
    }

    if (bulk_out_ep != 0) {
      usb_host_interface_claim(client_hdl, dev_hdl, 1, 0);
      usb_device_ready = true;
      Serial.println("USB MIDI device ready");
    } else {
      Serial.println("No bulk OUT endpoint found");
    }

  } else if (msg->event == USB_HOST_CLIENT_EVENT_DEV_GONE) {
    Serial.println("USB device disconnected");
    usb_device_ready = false;
    bulk_out_ep = 0;
    if (dev_hdl) {
      usb_host_interface_release(client_hdl, dev_hdl, 1);
      usb_host_device_close(client_hdl, dev_hdl);
      dev_hdl = NULL;
    }
  }
}

// USB host lib event task (core 0)
static void usb_host_lib_task(void* arg) {
  while (1) {
    uint32_t event_flags;
    usb_host_lib_handle_events(portMAX_DELAY, &event_flags);
  }
}

// USB client task - handles device events and drains the MIDI queue
static void usb_client_task(void* arg) {
  usb_host_client_config_t config = {
    .is_synchronous = false,
    .max_num_event_msg = 10,
    .async = {
      .client_event_callback = client_event_cb,
      .callback_arg = NULL
    }
  };
  usb_host_client_register(&config, &client_hdl);

  while (1) {
    // Handle USB client events (non-blocking)
    usb_host_client_handle_events(client_hdl, pdMS_TO_TICKS(1));

    // Drain MIDI queue and send via USB
    if (usb_device_ready && bulk_out_ep != 0) {
      uint8_t packet[4];
      while (xQueueReceive(usbMidiQueue, packet, 0) == pdTRUE) {
        usb_transfer_t* transfer = NULL;
        if (usb_host_transfer_alloc(4, 0, &transfer) == ESP_OK) {
          memcpy(transfer->data_buffer, packet, 4);
          transfer->num_bytes = 4;
          transfer->device_handle = dev_hdl;
          transfer->bEndpointAddress = bulk_out_ep;
          transfer->callback = transfer_cb;
          transfer->context = NULL;
          usb_host_transfer_submit(transfer);
        }
      }
    }
  }
}

// ---- BLE MIDI PARSER (WIDI Core / LinnStrument MPE) ----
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
        enqueueMidiMessage(b, 0, 0);
        awaitingTimestamp = true;
      }
    } else {
      dataConsumed++;
      if (dataConsumed <= 2) msgBuf[dataConsumed] = b;
      if (dataConsumed >= dataExpected) {
        enqueueMidiMessage(msgBuf[0],
                           dataExpected >= 1 ? msgBuf[1] : 0,
                           dataExpected >= 2 ? msgBuf[2] : 0);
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

class MidiCharacteristicCallbacks : public BLECharacteristicCallbacks {
  void onWrite(BLECharacteristic* pCharacteristic) {
    String value = pCharacteristic->getValue();
    // OXI One: exactly [header][timestamp][status][data1][data2]
    if (value.length() >= 5) {
      enqueueMidiMessage((uint8_t)value[2],
                         (uint8_t)value[3],
                         (uint8_t)value[4]);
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
  pClient = BLEDevice::createClient();
  pClient->setClientCallbacks(new MyClientCallbacks());
  pClient->connect(targetDevice);
  if (!pClient->isConnected()) {
    Serial.println(">>> FAILED - bailing out");
    targetDevice = nullptr;
    return;
  }
  Serial.println("Connected! Discovering services...");
  BLERemoteService* pService = pClient->getService(midiServiceUUID);
  if (pService == nullptr) pService = pClient->getService(midiServiceUUID_CME);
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
  pCharacteristic->registerForNotify([](BLERemoteCharacteristic* pChar,
                                        uint8_t* pData,
                                        size_t length,
                                        bool isNotify) {
    if (length > 2) parseBLEMIDI(pData, length);
  });
  centralConnected = true;
  Serial.println(">>> Successfully subscribed to WIDI Core!");
}

// ---- ARDUINO ENTRY POINTS ----

void setup() {
  Serial.begin(115200);
  delay(1000);

  usbMidiQueue = xQueueCreate(USB_MIDI_QUEUE_SIZE, 4);

  // Install USB host stack
  usb_host_config_t host_config = {
    .skip_phy_setup = false,
    .intr_flags = ESP_INTR_FLAG_LEVEL1
  };
  ESP_ERROR_CHECK(usb_host_install(&host_config));

  // USB tasks on core 0, BLE runs on core 0 too but they cooperate via queue
  xTaskCreatePinnedToCore(usb_host_lib_task, "usb_lib",  4096, NULL, 2, NULL, 0);
  xTaskCreatePinnedToCore(usb_client_task,   "usb_client", 4096, NULL, 2, NULL, 0);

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
