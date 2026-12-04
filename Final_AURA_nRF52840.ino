// /*
//   ================================================================
//   AURA PENDANT — Seeed XIAO nRF52840 Sense port
//   ================================================================

//   Ye file aapke ESP32-S3 wale code ka nRF52840-Sense port hai.
//   Sab major features maintain kiye gaye hain:
//     - Custom BLE audio + text service
//     - BLE Battery service
//     - Google Fast Pair (Key-based pairing, Passkey, Account Key)
//     - Onboard PDM microphone (INMP441 ki jagah)
//     - Touch (TTP223) sleep/wake
//     - LED breathing effect
//     - Low power mode (SoftDevice automatic sleep se)

//   BOARD / LIBRARY REQUIREMENTS (Arduino IDE):
//   --------------------------------------------
//   1) Board package : "Seeed nRF52 Boards" -> "Seeed XIAO nRF52840 Sense"
//      (ye Adafruit_nRF52_Arduino core par based hai, isliye Bluefruit.h
//       available hoga)
//   2) Library: "PDM" (bundled with the board package — onboard mic ke liye)
//   3) Library: "Crypto" by Rhys Weatherley (Arduino Library Manager se)
//      -> SHA256 aur AES128 ke liye
//   4) Library: "micro-ecc" (kmackay/micro-ecc, github se manually add karna
//      pad sakta hai agar Library Manager mein na mile) -> ECDH (P-256)
//      shared secret ke liye. Header: uECC.h

//   IMPORTANT CAVEATS (please read):
//   --------------------------------------------
//   - Yeh code maine bina physical board ke likha hai (yahan compile/flash
//     karne ka toolchain available nahi hai), isliye pehli baar upload karne
//     se pehle ek chhota sanity-test zaroor kar lena — khaaskar:
//       * PDM mic ka sample format / gain
//       * Battery ADC calibration (voltage divider XIAO Sense mein built-in
//         hai, lekin resistor tolerance board-to-board thoda vary karta hai)
//       * Fast Pair crypto ka byte-order (uECC vs mbedtls ka endianness
//         kabhi kabhi differ karta hai) — Google Fast Pair validator app se
//         test kar lena best hai.
//   - TOUCH_PIN aur LED pin XIAO Sense ke free GPIO se map kiye hain — apni
//     wiring ke hisaab se badal lena.
// */

// #include <Arduino.h>
// #include <bluefruit.h>
// #include <PDM.h>

// #include <Adafruit_LittleFS.h>
// #include <InternalFileSystem.h>
// using namespace Adafruit_LittleFS_Namespace;

// #include <Crypto.h>
// #include <SHA256.h>
// #include <AES.h>
// #include <uECC.h>


// // ================================================================
// // CUSTOM BLE SERVICE (audio + text) — same UUIDs as original
// // ================================================================

// #define SERVICE_UUID   "12345678-1234-1234-1234-123456789abc"
// #define AUDIO_UUID     "12345678-1234-1234-1234-123456789abd"
// #define TEXT_UUID      "12345678-1234-1234-1234-123456789abe"

// BLEService        customService(SERVICE_UUID);
// BLECharacteristic pAudioCharacteristic(AUDIO_UUID);
// BLECharacteristic pTextCharacteristic(TEXT_UUID);

// volatile bool deviceConnected = false;
// volatile uint16_t activeConnHandle = BLE_CONN_HANDLE_INVALID;
// volatile unsigned long connectTimestamp = 0;
// volatile bool mtuDebugPrinted = false;


// // ================================================================
// // AUDIO
// // ================================================================

// #define AUDIO_CHUNK_PAYLOAD 90


// // ================================================================
// // BATTERY SERVICE (Adafruit's built-in Battery Service helper)
// // ================================================================

// BLEBas blebas;

// // XIAO nRF52840 (Sense) onboard battery-read pin + enable pin.
// // VBAT_ENABLE must be pulled LOW to close the resistor-divider
// // read circuit before analogRead(PIN_VBAT).
// #ifndef PIN_VBAT
// #define PIN_VBAT A0
// #endif
// #ifndef VBAT_ENABLE
// #define VBAT_ENABLE D14   // some cores name this P0_14 / VBAT_ENABLE
// #endif

// unsigned long lastBatteryCheck = 0;
// const unsigned long BATTERY_INTERVAL = 10000;


// // ================================================================
// // BATTERY FILTER
// // ================================================================

// #define FILTER_SAMPLES 30
// uint16_t adcSamplesHistory[FILTER_SAMPLES] = {0};
// int historyIndex = 0;
// bool historyFull = false;


// // ================================================================
// // GOOGLE FAST PAIR
// // ================================================================

// #define FASTPAIR_SERVICE_UUID_16   0xFE2C

// #define MODEL_ID_CHAR_UUID \
//         "FE2C1233-8366-4814-8EB0-01DE32100BEA"

// #define KEYBASED_PAIRING_CHAR_UUID \
//         "FE2C1234-8366-4814-8EB0-01DE32100BEA"

// #define PASSKEY_CHAR_UUID \
//         "FE2C1235-8366-4814-8EB0-01DE32100BEA"

// #define ACCOUNTKEY_CHAR_UUID \
//         "FE2C1236-8366-4814-8EB0-01DE32100BEA"

// const uint8_t MODEL_ID[3] = { 0x23, 0xD0, 0xBB };

// BLEService        fastPairService(FASTPAIR_SERVICE_UUID_16);
// BLECharacteristic pModelIdChar(MODEL_ID_CHAR_UUID);
// BLECharacteristic pKeyBasedPairingChar(KEYBASED_PAIRING_CHAR_UUID);
// BLECharacteristic pPasskeyChar(PASSKEY_CHAR_UUID);
// BLECharacteristic pAccountKeyChar(ACCOUNTKEY_CHAR_UUID);

// #define ANTISPOOF_PRIVKEY_LEN 32
// uint8_t antiSpoofingPrivateKey[ANTISPOOF_PRIVKEY_LEN];
// bool fastPairKeyLoaded = false;


// // ================================================================
// // PDM MICROPHONE (onboard MP34DT05, INMP441 ki jagah)
// // ================================================================

// #define SAMPLE_RATE   16000
// #define CHUNK_SIZE    512     // bytes (256 x int16 samples)

// struct AudioChunk
// {
//     uint8_t data[CHUNK_SIZE];
//     size_t len;
//     uint32_t captureUs;   // micros() jab ye chunk poora hua tha (real mic timing)
// };

// QueueHandle_t audioQueue = NULL;
// TaskHandle_t  bleSendTaskHandle = NULL;

// static int16_t pdmRawBuffer[CHUNK_SIZE / 2];
// volatile bool pdmRunning = false;


// // ================================================================
// // POWER MANAGEMENT
// // ================================================================

// volatile bool lowPowerMode = false;
// volatile bool powerTransitionPending = false;
// volatile bool wakeRequested = false;

// // NOTE: nRF52840 ke saath jab BLE SoftDevice active hota hai, CPU
// // automatically har idle moment par sleep (WFE) mein chala jaata hai —
// // ESP32 ke esp_pm_configure()/light-sleep jaisa manual config karne ki
// // zaroorat nahi. Hum sirf audio/PDM peripheral ko on/off karke power
// // bachate hain, jaisa neeche enterLowPowerMode()/exitLowPowerMode() mein
// // hai.


// // ================================================================
// // TOUCH CONTROL
// // ================================================================

// #define TOUCH_PIN D1        // TTP223 OUT -> XIAO D1 se connect karein
// #define TOUCH_ACTIVE HIGH

// volatile bool touchWakeArmed = true;
// unsigned long lastTouchEvent = 0;
// const unsigned long TOUCH_DEBOUNCE_MS = 300;


// // ================================================================
// // LED
// // ================================================================

// // XIAO nRF52840 Sense ka onboard LED (LED_BUILTIN) active-LOW hota hai.
// #define LED_PIN LED_BUILTIN
// #define LED_ACTIVE_LOW true

// int ledBrightness = -10;
// int ledFadeAmount = 5;
// unsigned long lastLedUpdate = 0;
// const unsigned long LED_FADE_INTERVAL = 100;

// void writeLed(int brightness)
// {
//     int duty = LED_ACTIVE_LOW ? (255 - brightness) : brightness;
//     analogWrite(LED_PIN, duty);
// }


// // ================================================================
// // FAST PAIR KEY STORAGE (InternalFS ki jagah ESP32 ke Preferences ki)
// // ================================================================

// void provision_fastpair_key(const uint8_t* key, size_t len)
// {
//     InternalFS.begin();

//     File file(InternalFS);
//     file.open("/fp_priv.bin", FILE_O_WRITE);
//     file.write(key, len);
//     file.close();

//     Serial.println("Fast Pair private key stored in InternalFS.");
// }

// bool load_fastpair_key()
// {
//     InternalFS.begin();

//     File file(InternalFS);
//     if (!file.open("/fp_priv.bin", FILE_O_READ))
//     {
//         Serial.println("WARNING: Fast Pair key not provisioned yet.");
//         return false;
//     }

//     int32_t n = file.read(antiSpoofingPrivateKey, ANTISPOOF_PRIVKEY_LEN);
//     file.close();

//     if (n != ANTISPOOF_PRIVKEY_LEN)
//     {
//         Serial.println("WARNING: Fast Pair key length mismatch.");
//         return false;
//     }

//     return true;
// }


// // ================================================================
// // CRYPTO - ECDH (micro-ecc, secp256r1) — mbedtls ecdh ki jagah
// // ================================================================

// static int uecc_rng(uint8_t* dest, unsigned size)
// {
//     for (unsigned i = 0; i < size; i++)
//     {
//         dest[i] = (uint8_t)random(0, 256);
//     }
//     return 1;
// }

// bool derive_shared_secret(
//     const uint8_t* peerPublicKey65,  // 0x04 || X(32) || Y(32) format
//     size_t peerPubLen,
//     uint8_t* sharedSecretOut,        // 32 bytes out
//     size_t* outLen
// )
// {
//     if (peerPubLen != 65 || peerPublicKey65[0] != 0x04)
//     {
//         Serial.println("ECDH: unexpected public key format");
//         return false;
//     }

//     // micro-ecc wants raw X||Y (64 bytes), no 0x04 prefix.
//     const uint8_t* rawXY = peerPublicKey65 + 1;

//     const struct uECC_Curve_t* curve = uECC_secp256r1();

//     int ok = uECC_shared_secret(
//         rawXY,
//         antiSpoofingPrivateKey,
//         sharedSecretOut,
//         curve
//     );

//     if (!ok)
//     {
//         Serial.println("ECDH: shared secret computation failed");
//         return false;
//     }

//     *outLen = 32;
//     return true;
// }


// // ================================================================
// // SHA256 (Crypto library)
// // ================================================================

// void sha256_hash(const uint8_t* data, size_t len, uint8_t out[32])
// {
//     SHA256 sha;
//     sha.reset();
//     sha.update(data, len);
//     sha.finalize(out, 32);
// }


// // ================================================================
// // AES ECB (Crypto library, AES128)
// // ================================================================

// void aes_ecb_decrypt(const uint8_t key[16], const uint8_t in[16], uint8_t out[16])
// {
//     AES128 aes;
//     aes.setKey(key, 16);
//     aes.decryptBlock(out, in);
// }

// void aes_ecb_encrypt(const uint8_t key[16], const uint8_t in[16], uint8_t out[16])
// {
//     AES128 aes;
//     aes.setKey(key, 16);
//     aes.encryptBlock(out, in);
// }


// // ================================================================
// // BATTERY
// // ================================================================

// uint8_t getBatteryPercentage()
// {
//     digitalWrite(VBAT_ENABLE, LOW);   // divider circuit close karo
//     delayMicroseconds(200);

//     uint32_t currentSum = 0;
//     for (int i = 0; i < 15; i++)
//     {
//         currentSum += analogRead(PIN_VBAT);
//         delayMicroseconds(500);
//     }

//     uint16_t currentAverageSample = currentSum / 15;

//     adcSamplesHistory[historyIndex] = currentAverageSample;
//     historyIndex = (historyIndex + 1) % FILTER_SAMPLES;
//     if (historyIndex == 0) historyFull = true;

//     uint32_t totalHistorySum = 0;
//     int samplesCount = historyFull ? FILTER_SAMPLES : historyIndex;
//     if (samplesCount <= 0) samplesCount = 1;

//     for (int i = 0; i < samplesCount; i++)
//     {
//         totalHistorySum += adcSamplesHistory[i];
//     }

//     float rawValue = (float)totalHistorySum / samplesCount;

//     // nRF52840 ADC: analogReadResolution(12) set kiya hai setup() mein,
//     // isliye max 4095 hi rahega, jaisa ESP32 wale code mein tha.
//     // XIAO Sense ka onboard voltage divider ~ (1M / 510k) hai aur ADC
//     // reference 3.6V hota hai by default — neeche wala calibration
//     // factor apni multimeter reading se fine-tune kar lena.
//     const float ADC_REF_VOLTAGE = 3.6f;
//     const float DIVIDER_RATIO   = 1.403f; // XIAO Sense datasheet approx
//     const float ADC_CALIBRATION = 1.0f;   // apni measured value se adjust karein

//     float pinVoltage = ((rawValue * ADC_REF_VOLTAGE) / 4095.0f) * ADC_CALIBRATION;
//     float batteryVoltage = pinVoltage * DIVIDER_RATIO;

//     int percentage;

//     if (batteryVoltage >= 4.20f) percentage = 100;
//     else if (batteryVoltage >= 4.15f) percentage = 95 + (int)(((batteryVoltage - 4.15f) / 0.05f) * 5.0f);
//     else if (batteryVoltage >= 4.10f) percentage = 90 + (int)(((batteryVoltage - 4.10f) / 0.05f) * 5.0f);
//     else if (batteryVoltage >= 4.00f) percentage = 80 + (int)(((batteryVoltage - 4.00f) / 0.10f) * 10.0f);
//     else if (batteryVoltage >= 3.90f) percentage = 65 + (int)(((batteryVoltage - 3.90f) / 0.10f) * 15.0f);
//     else if (batteryVoltage >= 3.80f) percentage = 45 + (int)(((batteryVoltage - 3.80f) / 0.10f) * 20.0f);
//     else if (batteryVoltage >= 3.70f) percentage = 25 + (int)(((batteryVoltage - 3.70f) / 0.10f) * 20.0f);
//     else if (batteryVoltage >= 3.60f) percentage = 10 + (int)(((batteryVoltage - 3.60f) / 0.10f) * 15.0f);
//     else if (batteryVoltage >= 3.30f) percentage = (int)(((batteryVoltage - 3.30f) / 0.30f) * 10.0f);
//     else percentage = 0;

//     if (percentage > 100) percentage = 100;
//     if (percentage < 0) percentage = 0;

//     digitalWrite(VBAT_ENABLE, HIGH);  // divider band karke leakage current bachao

//     Serial.printf(
//         "[BATTERY] Raw ADC: %.1f | Battery: %.2fV | %d%%\n",
//         rawValue, batteryVoltage, percentage
//     );

//     return (uint8_t)percentage;
// }


// // ================================================================
// // BLE CONNECT / DISCONNECT CALLBACKS
// // ================================================================

// void connect_callback(uint16_t conn_handle)
// {
//     deviceConnected = true;
//     activeConnHandle = conn_handle;
//     connectTimestamp = millis();
//     mtuDebugPrinted = false;
//     Serial.println("Client Connected");

//     // APK khud MTU request nahi karta toh yahan se proactively maango,
//     // warna default 23-byte MTU par 180-byte audio notify() silently
//     // fail ho jaata hai.
//     BLEConnection* conn = Bluefruit.Connection(conn_handle);
//     if (conn != NULL)
//     {
//         conn->requestMtuExchange(247);
//         conn->requestDataLengthUpdate();
//         Serial.println("Requested MTU exchange (247) + data length update.");
//     }
// }

// void disconnect_callback(uint16_t conn_handle, uint8_t reason)
// {
//     deviceConnected = false;
//     activeConnHandle = BLE_CONN_HANDLE_INVALID;
//     Serial.println("Client Disconnected");
//     // Bluefruit.Advertising.restartOnDisconnect(true) already restarts
//     // advertising automatically — koi manual call ki zaroorat nahi.
// }


// // ================================================================
// // TEXT / APK CALLBACK
// // ================================================================

// void text_write_callback(uint16_t conn_hdl, BLECharacteristic* chr, uint8_t* data, uint16_t len)
// {
//     if (len == 0) return;

//     // nRF52 core ke WString.h mein String(const char*, length) overload
//     // nahi hai (ESP32 core mein hota hai), isliye pehle null-terminated
//     // buffer banao.
//     char buf[65];
//     size_t copyLen = (len < sizeof(buf) - 1) ? len : (sizeof(buf) - 1);
//     memcpy(buf, data, copyLen);
//     buf[copyLen] = '\0';

//     String value(buf);
//     value.trim();

//     Serial.print("BLE command received: [");
//     Serial.print(value);
//     Serial.println("]");

//     if (value.equalsIgnoreCase("SLEEP"))
//     {
//         Serial.println("SLEEP command received.");
//         if (!lowPowerMode)
//         {
//             lowPowerMode = true;
//             powerTransitionPending = true;
//             Serial.println("Entering low-power mode...");
//         }
//         return;
//     }

//     if (value.equalsIgnoreCase("WAKE"))
//     {
//         Serial.println("WAKE command received.");
//         if (lowPowerMode)
//         {
//             lowPowerMode = false;
//             wakeRequested = true;
//             Serial.println("Leaving low-power mode...");
//         }
//         return;
//     }

//     Serial.print("Transcription Update: ");
//     Serial.println(value.c_str());
// }


// // ================================================================
// // FAST PAIR - KEY BASED PAIRING
// // ================================================================

// void keybased_pairing_write_callback(uint16_t conn_hdl, BLECharacteristic* chr, uint8_t* data, uint16_t len)
// {
//     if (!fastPairKeyLoaded)
//     {
//         Serial.println("ERROR: Fast Pair key not loaded.");
//         return;
//     }

//     Serial.printf("KeyBasedPairing write received, %d bytes\n", len);

//     if (len < (16 + 65))
//     {
//         Serial.println("ERROR: Unexpected payload length.");
//         return;
//     }

//     const uint8_t* encryptedRequest = data;
//     const uint8_t* peerPublicKey = data + 16;
//     size_t peerPubLen = 65;

//     uint8_t sharedSecret[32];
//     size_t sharedLen = 0;

//     if (!derive_shared_secret(peerPublicKey, peerPubLen, sharedSecret, &sharedLen))
//     {
//         Serial.println("ERROR: ECDH failed.");
//         return;
//     }

//     uint8_t aesKey[32];
//     sha256_hash(sharedSecret, sharedLen, aesKey);

//     uint8_t decrypted[16];
//     aes_ecb_decrypt(aesKey, encryptedRequest, decrypted);

//     Serial.print("Decrypted request type byte: 0x");
//     Serial.println(decrypted[0], HEX);

//     uint8_t response[16] = {0};
//     response[0] = 0x01;

//     uint8_t encryptedResponse[16];
//     aes_ecb_encrypt(aesKey, response, encryptedResponse);

//     pKeyBasedPairingChar.notify(encryptedResponse, 16);

//     Serial.println("Key-based Pairing response sent.");
// }


// // ================================================================
// // FAST PAIR - PASSKEY
// // ================================================================

// void passkey_write_callback(uint16_t conn_hdl, BLECharacteristic* chr, uint8_t* data, uint16_t len)
// {
//     Serial.printf("Passkey characteristic write, %d bytes\n", len);
// }


// // ================================================================
// // FAST PAIR - ACCOUNT KEY
// // ================================================================

// void accountkey_write_callback(uint16_t conn_hdl, BLECharacteristic* chr, uint8_t* data, uint16_t len)
// {
//     if (len != 16)
//     {
//         Serial.println("ERROR: Unexpected Account Key length.");
//         return;
//     }

//     Serial.println("Account Key received, storing to InternalFS.");

//     InternalFS.begin();
//     File file(InternalFS);
//     file.open("/fp_account0.bin", FILE_O_WRITE);
//     file.write(data, 16);
//     file.close();
// }


// // ================================================================
// // PDM MIC SETUP (I2S ki jagah — onboard MP34DT05)
// // ================================================================

// // Staging buffer: PDM.available() har callback mein alag-alag amount
// // return karta hai (kabhi kam, kabhi zyada). Pehle hum jo bhi mila
// // wahi ek variable-length "chunk" bana kar BLE pe bhej dete the — iska
// // matlab har BLE packet mein audio ki duration alag-alag hoti thi.
// // Agar receiving app fixed-duration frames maan kar play karta hai, to
// // yehi cheez "kabhi fast kabhi slow" drift paida karti hai.
// //
// // Fix: samples ko yahan accumulate karo, aur sirf poore CHUNK_SIZE
// // (fixed 512 bytes = exactly 16ms @ 16kHz mono) ke frame hi queue
// // mein daalo. Bacha hua partial data agle callback ke liye rakha
// // jaata hai.
// static uint8_t pdmStagingBuffer[CHUNK_SIZE];
// static size_t  pdmStagingLen = 0;

// void onPDMdata()
// {
//     int bytesAvailable = PDM.available();
//     if (bytesAvailable <= 0) return;

//     if (bytesAvailable > (int)sizeof(pdmRawBuffer))
//     {
//         bytesAvailable = sizeof(pdmRawBuffer);
//     }

//     PDM.read(pdmRawBuffer, bytesAvailable);

//     if (lowPowerMode || !pdmRunning)
//     {
//         pdmStagingLen = 0;   // stale audio ko discard karo, mismatch na ho
//         return;
//     }

//     const uint8_t* src = (const uint8_t*)pdmRawBuffer;
//     size_t srcLen = (size_t)bytesAvailable;
//     size_t srcOffset = 0;

//     while (srcOffset < srcLen)
//     {
//         size_t spaceLeft = CHUNK_SIZE - pdmStagingLen;
//         size_t copyNow = (srcLen - srcOffset < spaceLeft)
//                          ? (srcLen - srcOffset)
//                          : spaceLeft;

//         memcpy(pdmStagingBuffer + pdmStagingLen, src + srcOffset, copyNow);
//         pdmStagingLen += copyNow;
//         srcOffset += copyNow;

//         if (pdmStagingLen == CHUNK_SIZE)
//         {
//             AudioChunk chunk;
//             chunk.len = CHUNK_SIZE;
//             chunk.captureUs = micros();   // asli mic timing yahin record hoti hai
//             memcpy(chunk.data, pdmStagingBuffer, CHUNK_SIZE);
//             pdmStagingLen = 0;

//             if (audioQueue != NULL)
//             {
//                 // PDM callback FreeRTOS task-context mein chalta hai
//                 // (ISR nahi), isliye normal xQueueSend safe hai.
//                 if (xQueueSend(audioQueue, &chunk, 0) != pdTRUE)
//                 {
//                     // Queue bhari hai — sabse purana chunk drop karke
//                     // is naye ko jagah do, taaki latency badhti na
//                     // jaaye (bacha hua backlog hi "fast catch-up" wala
//                     // symptom deta hai).
//                     AudioChunk discard;
//                     xQueueReceive(audioQueue, &discard, 0);
//                     xQueueSend(audioQueue, &chunk, 0);
//                 }
//             }
//         }
//     }
// }

// bool setup_pdm()
// {
//     Serial.println("Starting PDM mic...");

//     pdmStagingLen = 0;   // purana partial-frame data kabhi carry na ho

//     PDM.onReceive(onPDMdata);
//     PDM.setBufferSize(CHUNK_SIZE);

//     if (!PDM.begin(1, SAMPLE_RATE))   // mono, 16 kHz
//     {
//         Serial.println("PDM init failed!");
//         pdmRunning = false;
//         return false;
//     }

//     pdmRunning = true;
//     Serial.println("PDM mic started.");
//     return true;
// }

// void stop_pdm()
// {
//     if (!pdmRunning) return;

//     Serial.println("Stopping PDM mic for low power...");
//     PDM.end();
//     pdmRunning = false;
//     Serial.println("PDM mic stopped.");
// }


// // ================================================================
// // BLE SETUP
// // ================================================================

// void setup_ble()
// {
//     // IMPORTANT: nRF52/Bluefruit default ATT MTU is only 23 bytes
//     // (~20 bytes usable payload). ESP32 code used
//     // BLEDevice::setMTU(247) — yeh uska equivalent hai. Isko
//     // Bluefruit.begin() se PEHLE call karna zaroori hai.
//     // Adafruit ke apne streaming/high-throughput examples mein yeh call
//     // hamesha configPrphConn se PEHLE hoti hai — bina iske SoftDevice
//     // zyada bandwidth ke liye internal buffers reserve nahi karta, aur
//     // MTU 247 negotiate hone ke baad bhi actual throughput chhota rehta
//     // hai. Yeh maine pehle miss kar diya tha.
//     Bluefruit.configPrphBandwidth(BANDWIDTH_MAX);

//     Bluefruit.configPrphConn(
//         247,                                  // max MTU we'll support
//         BLE_GAP_EVENT_LENGTH_MIN,
//         20,                                   // bigger HVN notify queue (was: default ~5)
//         1                                     // max peripheral connections
//     );

//     // Audio streaming ke liye tight connection interval maangna zaroori
//     // hai — agar phone slow/default interval par settle ho jaaye
//     // (Android kabhi kabhi 30-50ms default use karta hai), to BLE radio
//     // ko itni baar airtime hi nahi milti ki 32KB/sec audio real-time
//     // mein nikal sake, aur queue peeche jama hoti jaati hai. Ye sirf
//     // hamari "preference" hai — phone final interval decide karta hai.
//     Bluefruit.Periph.setConnInterval(6, 12); // 7.5ms - 15ms

//     // NOTE: original ESP32 code kabhi connection interval ya PHY force
//     // nahi karta tha — sirf default negotiation par chalta tha. Yahan
//     // bhi wahi rakha hai; central (phone) jo bhi interval propose kare
//     // wahi accept karte hain, taaki koi renegotiation instability na ho.

//     Bluefruit.begin();
//     Bluefruit.setTxPower(4);
//     Bluefruit.setName("Aura Pendant");

//     Bluefruit.Periph.setConnectCallback(connect_callback);
//     Bluefruit.Periph.setDisconnectCallback(disconnect_callback);

//     // ------------------------------------------------------------
//     // CUSTOM SERVICE
//     // ------------------------------------------------------------

//     customService.begin();

//     pAudioCharacteristic.setProperties(CHR_PROPS_NOTIFY);
//     pAudioCharacteristic.setPermission(SECMODE_OPEN, SECMODE_NO_ACCESS);
//     pAudioCharacteristic.setMaxLen(AUDIO_CHUNK_PAYLOAD);
//     pAudioCharacteristic.begin();

//     pTextCharacteristic.setProperties(CHR_PROPS_WRITE);
//     pTextCharacteristic.setPermission(SECMODE_NO_ACCESS, SECMODE_OPEN);
//     pTextCharacteristic.setMaxLen(64);
//     pTextCharacteristic.setWriteCallback(text_write_callback);
//     pTextCharacteristic.begin();

//     // ------------------------------------------------------------
//     // BATTERY SERVICE (Adafruit built-in helper — 0x180F/0x2A19)
//     // ------------------------------------------------------------

//     blebas.begin();
//     blebas.write(getBatteryPercentage());

//     // ------------------------------------------------------------
//     // FAST PAIR SERVICE
//     // ------------------------------------------------------------

//     fastPairService.begin();

//     pModelIdChar.setProperties(CHR_PROPS_READ);
//     pModelIdChar.setPermission(SECMODE_OPEN, SECMODE_NO_ACCESS);
//     pModelIdChar.setFixedLen(3);
//     pModelIdChar.begin();
//     pModelIdChar.write(MODEL_ID, 3);

//     pKeyBasedPairingChar.setProperties(CHR_PROPS_WRITE | CHR_PROPS_NOTIFY);
//     pKeyBasedPairingChar.setPermission(SECMODE_OPEN, SECMODE_OPEN);
//     pKeyBasedPairingChar.setMaxLen(81);
//     pKeyBasedPairingChar.setWriteCallback(keybased_pairing_write_callback);
//     pKeyBasedPairingChar.begin();

//     pPasskeyChar.setProperties(CHR_PROPS_WRITE | CHR_PROPS_NOTIFY);
//     pPasskeyChar.setPermission(SECMODE_OPEN, SECMODE_OPEN);
//     pPasskeyChar.setMaxLen(16);
//     pPasskeyChar.setWriteCallback(passkey_write_callback);
//     pPasskeyChar.begin();

//     pAccountKeyChar.setProperties(CHR_PROPS_WRITE);
//     pAccountKeyChar.setPermission(SECMODE_NO_ACCESS, SECMODE_OPEN);
//     pAccountKeyChar.setMaxLen(16);
//     pAccountKeyChar.setWriteCallback(accountkey_write_callback);
//     pAccountKeyChar.begin();

//     // ------------------------------------------------------------
//     // ADVERTISING
//     // ------------------------------------------------------------

//     Bluefruit.Advertising.addFlags(BLE_GAP_ADV_FLAGS_LE_ONLY_GENERAL_DISC_MODE);

//     // Fast Pair service-data: type 0x16, UUID16 (LE) + Model ID (3 bytes)
//     uint8_t fpAdvData[6];
//     fpAdvData[0] = (uint8_t)(FASTPAIR_SERVICE_UUID_16 & 0xFF);
//     fpAdvData[1] = (uint8_t)(FASTPAIR_SERVICE_UUID_16 >> 8);
//     fpAdvData[2] = MODEL_ID[0];
//     fpAdvData[3] = MODEL_ID[1];
//     fpAdvData[4] = MODEL_ID[2];
//     Bluefruit.Advertising.addData(BLE_GAP_AD_TYPE_SERVICE_DATA, fpAdvData, 5);

//     Bluefruit.Advertising.addTxPower();
//     Bluefruit.Advertising.addService(customService);
//     Bluefruit.Advertising.addName();

//     Bluefruit.Advertising.restartOnDisconnect(true);
//     Bluefruit.Advertising.setInterval(32, 244);
//     Bluefruit.Advertising.setFastTimeout(30);
//     Bluefruit.Advertising.start(0);

//     Serial.println("Advertising and Services loaded successfully.");
// }


// // ================================================================
// // BLE SEND TASK (audio queue -> notify, same as original)
// // ================================================================

// // CHUNK_SIZE (512 bytes) = 256 samples @ 16kHz mono 16-bit = bilkul
// // 16ms ka audio. Ye chunk kitni bhi tezi se BLE radio bhej sakta ho,
// // use HAMESHA 16ms ke fasle par hi "release" karna hai — warna jab
// // radio free hota hai (fast) toh burst chala jaata hai aur jab busy
// // hota hai (slow) toh gap aa jaata hai, jo exactly "kabhi slow kabhi
// // fast" wala symptom deta hai. Yehi cheez ESP32 wale code mein
// // blocking I2S read + per-fragment delay naturally kar rahi thi.
// // Fallback duration agar kabhi timestamp available na ho (first chunk,
// // ya koi anomaly) — nominal 16kHz assumption, sirf as a safety default.
// #define CHUNK_DURATION_MS  (uint32_t)((CHUNK_SIZE / 2) * 1000UL / SAMPLE_RATE)

// // Kitna bhi ho jaaye, ek chunk ka gap itna kam ya itna zyada realistically
// // nahi ho sakta — agar timestamp se calculate kiya gap in bounds se bahar
// // nikle (jaise low-power wake ke turant baad, ya koi glitch), to hum
// // fallback duration use karte hain taaki koi ajeeb bahut lamba wait ya
// // zero-wait na ho jaaye.
// #define MIN_SANE_GAP_MS  8
// #define MAX_SANE_GAP_MS  40

// static uint32_t nextChunkDueMs = 0;
// static uint32_t lastCaptureUs = 0;
// static bool     haveLastCapture = false;

// void bleSendTask(void* pvParameters)
// {
//     AudioChunk chunk;

//     for (;;)
//     {
//         if (xQueueReceive(audioQueue, &chunk, pdMS_TO_TICKS(100)) == pdTRUE)
//         {
//             if (lowPowerMode) continue;
//             if (!deviceConnected) continue;

//             // --------------------------------------------------------
//             // REAL-TIME PACING: fixed 16ms maan lene ki jagah, mic ne
//             // asli mein is chunk aur pichle chunk ke beech kitna waqt
//             // liya tha (captureUs se), wahi gap yahan replay karo. Ye
//             // BLE/SoftDevice scheduling jitter ko bhi automatically
//             // absorb kar leta hai, kyunki hum "jaisa record hua waisa
//             // hi bhej rahe hain" — koi idealized assumption nahi.
//             // --------------------------------------------------------
//             uint32_t gapMs = CHUNK_DURATION_MS;   // safe default

//             if (haveLastCapture)
//             {
//                 uint32_t gapUs = chunk.captureUs - lastCaptureUs;  // wraparound-safe (unsigned)
//                 uint32_t candidateMs = gapUs / 1000UL;

//                 if (candidateMs >= MIN_SANE_GAP_MS && candidateMs <= MAX_SANE_GAP_MS)
//                 {
//                     gapMs = candidateMs;
//                 }
//                 // warna fallback (CHUNK_DURATION_MS) hi use hoga —
//                 // jaise low-power se wake hone ke baad ka pehla chunk.
//             }

//             lastCaptureUs = chunk.captureUs;
//             haveLastCapture = true;

//             uint32_t now = millis();

//             if (nextChunkDueMs == 0)
//             {
//                 nextChunkDueMs = now;   // pehla chunk turant bhejo
//             }

//             if (now < nextChunkDueMs)
//             {
//                 vTaskDelay(pdMS_TO_TICKS(nextChunkDueMs - now));
//             }
//             else if (now > nextChunkDueMs + 100)
//             {
//                 // Agar kisi wajah se (BLE disconnect glitch, PDM
//                 // restart, wgera) hum 100ms se zyada peeche reh gaye,
//                 // to purana schedule chhodo aur "abhi" se dobara shuru
//                 // karo — warna hum hamesha ke liye peeche hi rahenge
//                 // aur delay() calls jama hote jaate.
//                 nextChunkDueMs = now;
//             }

//             // --------------------------------------------------------
//             // FRAGMENTATION: is chunk ke andar fragments jitni jaldi
//             // ho sake bhejo (koi per-fragment delay nahi) — pacing
//             // sirf chunk-level par hai, fragment-level par nahi.
//             // --------------------------------------------------------
//             size_t maxPayload = AUDIO_CHUNK_PAYLOAD;

//             BLEConnection* conn = Bluefruit.Connection(activeConnHandle);
//             if (conn != NULL)
//             {
//                 uint16_t mtu = conn->getMtu();
//                 size_t usable = (mtu > 3) ? (size_t)(mtu - 3) : 20;
//                 if (usable < maxPayload) maxPayload = usable;
//             }
//             else
//             {
//                 maxPayload = 20;   // safe fallback = default un-negotiated MTU
//             }

//             size_t offset = 0;

//             while (offset < chunk.len)
//             {
//                 if (!deviceConnected || lowPowerMode) break;

//                 size_t currentLen =
//                     (chunk.len - offset < maxPayload)
//                     ? (chunk.len - offset)
//                     : maxPayload;

//                 bool sent = pAudioCharacteristic.notify(chunk.data + offset, currentLen);

//                 if (!sent)
//                 {
//                     // BLE stack ka internal HVN queue temporarily bhara
//                     // hai — backpressure hai, error nahi. Wahi fragment
//                     // dobara try karo, data kabhi drop mat karo.
//                     vTaskDelay(pdMS_TO_TICKS(2));
//                     continue;
//                 }

//                 offset += currentLen;
//             }

//             // Agla chunk uske ASLI recorded gap (gapMs) ke baad hi
//             // release hoga — chahe upar wala poora chunk 2ms mein
//             // nikal gaya ho ya 10ms mein. Ye fixed assumption ki
//             // jagah replay real capture timing use karta hai.
//             nextChunkDueMs += gapMs;
//         }
//     }
// }


// // ================================================================
// // TOUCH SLEEP / WAKE
// // ================================================================

// void configureTouchWakeup()
// {
//     pinMode(TOUCH_PIN, INPUT);
//     Serial.println("Touch pin configured (D1). SoftDevice auto-wakes on GPIO activity.");
// }

// void handleTouchControl()
// {
//     bool touched = (digitalRead(TOUCH_PIN) == TOUCH_ACTIVE);
//     unsigned long now = millis();

//     if (!touchWakeArmed)
//     {
//         if (!touched)
//         {
//             touchWakeArmed = true;
//             Serial.println("Touch released. Wake touch armed.");
//         }
//         return;
//     }

//     if (!touched) return;
//     if (now - lastTouchEvent < TOUCH_DEBOUNCE_MS) return;

//     lastTouchEvent = now;

//     if (!lowPowerMode)
//     {
//         Serial.println("TOUCH -> SLEEP");
//         lowPowerMode = true;
//         powerTransitionPending = true;
//         touchWakeArmed = false;
//     }
//     else
//     {
//         Serial.println("TOUCH -> WAKE");
//         lowPowerMode = false;
//         wakeRequested = true;
//         touchWakeArmed = false;
//     }
// }


// // ================================================================
// // LED BREATHING EFFECT
// // ================================================================

// void updateLedBreathing()
// {
//     if (lowPowerMode)
//     {
//         writeLed(0);
//         return;
//     }

//     unsigned long now = millis();
//     if (now - lastLedUpdate < LED_FADE_INTERVAL) return;
//     lastLedUpdate = now;

//     ledBrightness += ledFadeAmount;

//     if (ledBrightness >= 255)
//     {
//         ledBrightness = 255;
//         ledFadeAmount = -5;
//     }
//     else if (ledBrightness <= 0)
//     {
//         ledBrightness = 0;
//         ledFadeAmount = 5;
//     }

//     writeLed(ledBrightness);
// }


// // ================================================================
// // ENTER / EXIT LOW POWER
// // ================================================================

// void enterLowPowerMode()
// {
//     Serial.println("================================");
//     Serial.println("ENTERING LOW POWER MODE");
//     Serial.println("================================");

//     if (bleSendTaskHandle != NULL) vTaskSuspend(bleSendTaskHandle);
//     if (audioQueue != NULL) xQueueReset(audioQueue);

//     stop_pdm();

//     writeLed(0);

//     Serial.println("PDM mic released.");
//     Serial.println("BLE remains active.");
//     Serial.println("SoftDevice automatic sleep will now take over.");

//     powerTransitionPending = false;
// }

// void exitLowPowerMode()
// {
//     Serial.println("================================");
//     Serial.println("EXITING LOW POWER MODE");
//     Serial.println("================================");

//     setup_pdm();

//     if (bleSendTaskHandle != NULL) vTaskResume(bleSendTaskHandle);

//     writeLed(0);
//     ledBrightness = 0;
//     ledFadeAmount = 5;

//     Serial.println("PDM mic restarted.");
//     Serial.println("Normal operation restored.");

//     wakeRequested = false;
// }


// // ================================================================
// // SETUP
// // ================================================================

// void setup()
// {
//     Serial.begin(115200);
//     delay(500);

//     Serial.println();
//     Serial.println("================================");
//     Serial.println("AURA PENDANT (XIAO nRF52840 Sense)");
//     Serial.println("BLE + PDM AUDIO + BATTERY");
//     Serial.println("APK LOW-POWER CONTROL");
//     Serial.println("================================");

//     // ------------------------------------------------------------
//     // LED
//     // ------------------------------------------------------------

//     pinMode(LED_PIN, OUTPUT);
//     writeLed(0);
//     ledBrightness = 0;
//     ledFadeAmount = 5;

//     // ------------------------------------------------------------
//     // TOUCH
//     // ------------------------------------------------------------

//     configureTouchWakeup();
//     delay(1000);

//     // ------------------------------------------------------------
//     // ADC
//     // ------------------------------------------------------------

//     pinMode(VBAT_ENABLE, OUTPUT);
//     digitalWrite(VBAT_ENABLE, HIGH);   // start disabled
//     analogReadResolution(12);          // 0-4095, ESP32 code ke jaisa

//     // ------------------------------------------------------------
//     // RANDOM SEED (uECC RNG ke liye)
//     // ------------------------------------------------------------

//     randomSeed(analogRead(PIN_VBAT) ^ micros());
//     uECC_set_rng(&uecc_rng);

//     // ------------------------------------------------------------
//     // FAST PAIR KEY
//     // ------------------------------------------------------------

//     fastPairKeyLoaded = load_fastpair_key();

//     // ------------------------------------------------------------
//     // BATTERY FILTER INIT
//     // ------------------------------------------------------------

//     Serial.println("Initializing battery filter...");
//     for (int i = 0; i < FILTER_SAMPLES; i++)
//     {
//         getBatteryPercentage();
//         delay(10);
//     }

//     // ------------------------------------------------------------
//     // PDM MIC
//     // ------------------------------------------------------------

//     setup_pdm();

//     // ------------------------------------------------------------
//     // BLE
//     // ------------------------------------------------------------

//     setup_ble();

//     // ------------------------------------------------------------
//     // AUDIO QUEUE
//     // ------------------------------------------------------------

//     audioQueue = xQueueCreate(24, sizeof(AudioChunk));
//     if (audioQueue == NULL)
//     {
//         Serial.println("ERROR: Audio queue creation failed!");
//     }

//     // ------------------------------------------------------------
//     // BLE SEND TASK
//     // (PDM capture ka apna task nahi chahiye — onPDMdata() callback
//     //  hi seedha queue mein data daal deta hai)
//     // ------------------------------------------------------------

//     xTaskCreate(
//         bleSendTask,
//         "ble_send",
//         4096,
//         NULL,
//         1,
//         &bleSendTaskHandle
//     );

//     Serial.println();
//     Serial.println("================================");
//     Serial.println("LIVE STREAMING MODE READY");
//     Serial.println("APK / TOUCH POWER CONTROL:");
//     Serial.println("  SLEEP -> Low Power Mode");
//     Serial.println("  WAKE  -> Normal Mode");
//     Serial.println("  TOUCH -> Toggle Sleep/Wake");
//     Serial.println("================================");
// }


// // ================================================================
// // LOOP
// // ================================================================

// void loop()
// {
//     unsigned long currentMillis = millis();

//     handleTouchControl();
//     updateLedBreathing();

//     // Connect hone ke turant baad (3 sec) MTU print kar do — battery
//     // cycle (10 sec) ka wait mat karo, taaki Serial Monitor mein
//     // turant dikh jaaye ki negotiation ho paayi ya nahi.
//     if (deviceConnected && !mtuDebugPrinted && (currentMillis - connectTimestamp > 3000))
//     {
//         BLEConnection* mtuConn = Bluefruit.Connection(activeConnHandle);
//         if (mtuConn != NULL)
//         {
//             Serial.println("================================");
//             Serial.printf("[DEBUG] Negotiated MTU after connect: %d bytes\n", mtuConn->getMtu());
//             Serial.println("================================");
//             mtuDebugPrinted = true;
//         }
//     }

//     if (lowPowerMode && powerTransitionPending)
//     {
//         enterLowPowerMode();
//     }

//     if (!lowPowerMode && wakeRequested)
//     {
//         exitLowPowerMode();
//     }

//     if (currentMillis - lastBatteryCheck >= BATTERY_INTERVAL)
//     {
//         lastBatteryCheck = currentMillis;

//         uint8_t batPercent = getBatteryPercentage();

//         if (deviceConnected)
//         {
//             blebas.write(batPercent);
//             blebas.notify(batPercent);
//             Serial.println("Battery level notified to client.");

//             BLEConnection* dbgConn = Bluefruit.Connection(activeConnHandle);
//             if (dbgConn != NULL)
//             {
//                 Serial.printf("[DEBUG] Current negotiated MTU: %d bytes\n", dbgConn->getMtu());
//             }
//         }
//     }

//     if (lowPowerMode)
//     {
//         // Manual light-sleep call ki zaroorat nahi — SoftDevice khud
//         // idle time mein CPU ko sleep karwa deta hai jab BLE stack
//         // ready hota hai. Hum sirf loop ko relax karte hain.
//         delay(100);
//         return;
//     }

//     delay(10);
// }






































































/*
  ================================================================
  AURA PENDANT — Seeed XIAO nRF52840 Sense port
  ================================================================

  Ye file aapke ESP32-S3 wale code ka nRF52840-Sense port hai.
  Sab major features maintain kiye gaye hain:
    - Custom BLE audio + text service
    - BLE Battery service
    - Google Fast Pair (Key-based pairing, Passkey, Account Key)
    - Onboard PDM microphone (INMP441 ki jagah)
    - Touch (TTP223) sleep/wake
    - LED breathing effect
    - Low power mode (SoftDevice automatic sleep se)

  BOARD / LIBRARY REQUIREMENTS (Arduino IDE):
  --------------------------------------------
  1) Board package : "Seeed nRF52 Boards" -> "Seeed XIAO nRF52840 Sense"
     (ye Adafruit_nRF52_Arduino core par based hai, isliye Bluefruit.h
      available hoga)
  2) Library: "PDM" (bundled with the board package — onboard mic ke liye)
  3) Library: "Crypto" by Rhys Weatherley (Arduino Library Manager se)
     -> SHA256 aur AES128 ke liye
  4) Library: "micro-ecc" (kmackay/micro-ecc, github se manually add karna
     pad sakta hai agar Library Manager mein na mile) -> ECDH (P-256)
     shared secret ke liye. Header: uECC.h

  IMPORTANT CAVEATS (please read):
  --------------------------------------------
  - Yeh code maine bina physical board ke likha hai (yahan compile/flash
    karne ka toolchain available nahi hai), isliye pehli baar upload karne
    se pehle ek chhota sanity-test zaroor kar lena — khaaskar:
      * PDM mic ka sample format / gain
      * Battery ADC calibration (voltage divider XIAO Sense mein built-in
        hai, lekin resistor tolerance board-to-board thoda vary karta hai)
      * Fast Pair crypto ka byte-order (uECC vs mbedtls ka endianness
        kabhi kabhi differ karta hai) — Google Fast Pair validator app se
        test kar lena best hai.
  - TOUCH_PIN aur LED pin XIAO Sense ke free GPIO se map kiye hain — apni
    wiring ke hisaab se badal lena.
*/

// #include <Arduino.h>
// #include <bluefruit.h>
// #include <PDM.h>

// #include <Adafruit_LittleFS.h>
// #include <InternalFileSystem.h>
// using namespace Adafruit_LittleFS_Namespace;

// #include <Crypto.h>
// #include <SHA256.h>
// #include <AES.h>
// #include <uECC.h>


// // ================================================================
// // CUSTOM BLE SERVICE (audio + text) — same UUIDs as original
// // ================================================================

// #define SERVICE_UUID   "12345678-1234-1234-1234-123456789abc"
// #define AUDIO_UUID     "12345678-1234-1234-1234-123456789abd"
// #define TEXT_UUID      "12345678-1234-1234-1234-123456789abe"

// BLEService        customService(SERVICE_UUID);
// BLECharacteristic pAudioCharacteristic(AUDIO_UUID);
// BLECharacteristic pTextCharacteristic(TEXT_UUID);

// volatile bool deviceConnected = false;
// volatile uint16_t activeConnHandle = BLE_CONN_HANDLE_INVALID;
// volatile unsigned long connectTimestamp = 0;
// volatile bool mtuDebugPrinted = false;


// // ================================================================
// // AUDIO
// // ================================================================

// #define AUDIO_CHUNK_PAYLOAD 90


// // ================================================================
// // BATTERY SERVICE (Adafruit's built-in Battery Service helper)
// // ================================================================

// BLEBas blebas;

// // XIAO nRF52840 (Sense) onboard battery-read pin + enable pin.
// // VBAT_ENABLE must be pulled LOW to close the resistor-divider
// // read circuit before analogRead(PIN_VBAT).
// #ifndef PIN_VBAT
// #define PIN_VBAT P0_31
// #endif
// #ifndef VBAT_ENABLE
// #define VBAT_ENABLE P0_14  // some cores name this P0_14 / VBAT_ENABLE
// #endif

// unsigned long lastBatteryCheck = 0;
// const unsigned long BATTERY_INTERVAL = 10000;


// // ================================================================
// // BATTERY FILTER
// // ================================================================

// #define FILTER_SAMPLES 30
// uint16_t adcSamplesHistory[FILTER_SAMPLES] = {0};
// int historyIndex = 0;
// bool historyFull = false;


// // ================================================================
// // GOOGLE FAST PAIR
// // ================================================================

// #define FASTPAIR_SERVICE_UUID_16   0xFE2C

// #define MODEL_ID_CHAR_UUID \
//         "FE2C1233-8366-4814-8EB0-01DE32100BEA"

// #define KEYBASED_PAIRING_CHAR_UUID \
//         "FE2C1234-8366-4814-8EB0-01DE32100BEA"

// #define PASSKEY_CHAR_UUID \
//         "FE2C1235-8366-4814-8EB0-01DE32100BEA"

// #define ACCOUNTKEY_CHAR_UUID \
//         "FE2C1236-8366-4814-8EB0-01DE32100BEA"

// const uint8_t MODEL_ID[3] = { 0x23, 0xD0, 0xBB };

// BLEService        fastPairService(FASTPAIR_SERVICE_UUID_16);
// BLECharacteristic pModelIdChar(MODEL_ID_CHAR_UUID);
// BLECharacteristic pKeyBasedPairingChar(KEYBASED_PAIRING_CHAR_UUID);
// BLECharacteristic pPasskeyChar(PASSKEY_CHAR_UUID);
// BLECharacteristic pAccountKeyChar(ACCOUNTKEY_CHAR_UUID);

// #define ANTISPOOF_PRIVKEY_LEN 32
// uint8_t antiSpoofingPrivateKey[ANTISPOOF_PRIVKEY_LEN];
// bool fastPairKeyLoaded = false;


// // ================================================================
// // PDM MICROPHONE (onboard MP34DT05, INMP441 ki jagah)
// // ================================================================

// #define SAMPLE_RATE   16000
// #define CHUNK_SIZE    512     // bytes (256 x int16 samples)

// struct AudioChunk
// {
//     uint8_t data[CHUNK_SIZE];
//     size_t len;
//     uint32_t captureUs;   // micros() jab ye chunk poora hua tha (real mic timing)
// };

// QueueHandle_t audioQueue = NULL;
// TaskHandle_t  bleSendTaskHandle = NULL;

// static int16_t pdmRawBuffer[CHUNK_SIZE / 2];
// volatile bool pdmRunning = false;


// // ================================================================
// // POWER MANAGEMENT
// // ================================================================

// volatile bool lowPowerMode = false;
// volatile bool powerTransitionPending = false;
// volatile bool wakeRequested = false;

// // NOTE: nRF52840 ke saath jab BLE SoftDevice active hota hai, CPU
// // automatically har idle moment par sleep (WFE) mein chala jaata hai —
// // ESP32 ke esp_pm_configure()/light-sleep jaisa manual config karne ki
// // zaroorat nahi. Hum sirf audio/PDM peripheral ko on/off karke power
// // bachate hain, jaisa neeche enterLowPowerMode()/exitLowPowerMode() mein
// // hai.


// // ================================================================
// // TOUCH CONTROL
// // ================================================================

// #define TOUCH_PIN D1        // TTP223 OUT -> XIAO D1 se connect karein
// #define TOUCH_ACTIVE HIGH

// volatile bool touchWakeArmed = true;
// unsigned long lastTouchEvent = 0;
// const unsigned long TOUCH_DEBOUNCE_MS = 300;


// // ================================================================
// // LED
// // ================================================================

// // XIAO nRF52840 Sense ka onboard LED (LED_BUILTIN) active-LOW hota hai.
// #define LED_PIN D2
// #define LED_ACTIVE_LOW false


// int ledBrightness = -10;
// int ledFadeAmount = 5;
// unsigned long lastLedUpdate = 0;
// const unsigned long LED_FADE_INTERVAL = 100;

// void writeLed(int brightness)
// {
//     int duty = LED_ACTIVE_LOW ? (255 - brightness) : brightness;
//     analogWrite(LED_PIN, duty);
// }


// // ================================================================
// // FAST PAIR KEY STORAGE (InternalFS ki jagah ESP32 ke Preferences ki)
// // ================================================================

// void provision_fastpair_key(const uint8_t* key, size_t len)
// {
//     InternalFS.begin();

//     File file(InternalFS);
//     file.open("/fp_priv.bin", FILE_O_WRITE);
//     file.write(key, len);
//     file.close();

//     Serial.println("Fast Pair private key stored in InternalFS.");
// }

// bool load_fastpair_key()
// {
//     InternalFS.begin();

//     File file(InternalFS);
//     if (!file.open("/fp_priv.bin", FILE_O_READ))
//     {
//         Serial.println("WARNING: Fast Pair key not provisioned yet.");
//         return false;
//     }

//     int32_t n = file.read(antiSpoofingPrivateKey, ANTISPOOF_PRIVKEY_LEN);
//     file.close();

//     if (n != ANTISPOOF_PRIVKEY_LEN)
//     {
//         Serial.println("WARNING: Fast Pair key length mismatch.");
//         return false;
//     }

//     return true;
// }


// // ================================================================
// // CRYPTO - ECDH (micro-ecc, secp256r1) — mbedtls ecdh ki jagah
// // ================================================================

// static int uecc_rng(uint8_t* dest, unsigned size)
// {
//     for (unsigned i = 0; i < size; i++)
//     {
//         dest[i] = (uint8_t)random(0, 256);
//     }
//     return 1;
// }

// bool derive_shared_secret(
//     const uint8_t* peerPublicKey65,  // 0x04 || X(32) || Y(32) format
//     size_t peerPubLen,
//     uint8_t* sharedSecretOut,        // 32 bytes out
//     size_t* outLen
// )
// {
//     if (peerPubLen != 65 || peerPublicKey65[0] != 0x04)
//     {
//         Serial.println("ECDH: unexpected public key format");
//         return false;
//     }

//     // micro-ecc wants raw X||Y (64 bytes), no 0x04 prefix.
//     const uint8_t* rawXY = peerPublicKey65 + 1;

//     const struct uECC_Curve_t* curve = uECC_secp256r1();

//     int ok = uECC_shared_secret(
//         rawXY,
//         antiSpoofingPrivateKey,
//         sharedSecretOut,
//         curve
//     );

//     if (!ok)
//     {
//         Serial.println("ECDH: shared secret computation failed");
//         return false;
//     }

//     *outLen = 32;
//     return true;
// }


// // ================================================================
// // SHA256 (Crypto library)
// // ================================================================

// void sha256_hash(const uint8_t* data, size_t len, uint8_t out[32])
// {
//     SHA256 sha;
//     sha.reset();
//     sha.update(data, len);
//     sha.finalize(out, 32);
// }


// // ================================================================
// // AES ECB (Crypto library, AES128)
// // ================================================================

// void aes_ecb_decrypt(const uint8_t key[16], const uint8_t in[16], uint8_t out[16])
// {
//     AES128 aes;
//     aes.setKey(key, 16);
//     aes.decryptBlock(out, in);
// }

// void aes_ecb_encrypt(const uint8_t key[16], const uint8_t in[16], uint8_t out[16])
// {
//     AES128 aes;
//     aes.setKey(key, 16);
//     aes.encryptBlock(out, in);
// }


// // ================================================================
// // BATTERY
// // ================================================================

// uint8_t getBatteryPercentage()
// {
//     digitalWrite(VBAT_ENABLE, LOW);   // divider circuit close karo
//     delayMicroseconds(200);

//     uint32_t currentSum = 0;
//     for (int i = 0; i < 15; i++)
//     {
//         currentSum += analogRead(PIN_VBAT);
//         delayMicroseconds(500);
//     }

//     uint16_t currentAverageSample = currentSum / 15;

//     adcSamplesHistory[historyIndex] = currentAverageSample;
//     historyIndex = (historyIndex + 1) % FILTER_SAMPLES;
//     if (historyIndex == 0) historyFull = true;

//     uint32_t totalHistorySum = 0;
//     int samplesCount = historyFull ? FILTER_SAMPLES : historyIndex;
//     if (samplesCount <= 0) samplesCount = 1;

//     for (int i = 0; i < samplesCount; i++)
//     {
//         totalHistorySum += adcSamplesHistory[i];
//     }

//     float rawValue = (float)totalHistorySum / samplesCount;

//     // nRF52840 ADC: analogReadResolution(12) set kiya hai setup() mein,
//     // isliye max 4095 hi rahega, jaisa ESP32 wale code mein tha.
//     // XIAO Sense ka onboard voltage divider ~ (1M / 510k) hai aur ADC
//     // reference 3.6V hota hai by default — neeche wala calibration
//     // factor apni multimeter reading se fine-tune kar lena.
//     // const float ADC_REF_VOLTAGE = 3.6f;
//     // const float DIVIDER_RATIO   = 1.403f; // XIAO Sense datasheet approx
//     // const float ADC_CALIBRATION = 1.0f;   // apni measured value se adjust karein



//     const float ADC_REF_VOLTAGE = 3.6f;
//     const float DIVIDER_RATIO   = 2.9608f; // (R16 + R17) / R17 = (1M + 510k) / 510k
//     const float ADC_CALIBRATION = 1.0f;   // apni measured value se adjust karein


//     float pinVoltage = ((rawValue * ADC_REF_VOLTAGE) / 4095.0f) * ADC_CALIBRATION;
//     float batteryVoltage = pinVoltage * DIVIDER_RATIO;

//     int percentage;

//     if (batteryVoltage >= 4.20f) percentage = 100;
//     else if (batteryVoltage >= 4.15f) percentage = 95 + (int)(((batteryVoltage - 4.15f) / 0.05f) * 5.0f);
//     else if (batteryVoltage >= 4.10f) percentage = 90 + (int)(((batteryVoltage - 4.10f) / 0.05f) * 5.0f);
//     else if (batteryVoltage >= 4.00f) percentage = 80 + (int)(((batteryVoltage - 4.00f) / 0.10f) * 10.0f);
//     else if (batteryVoltage >= 3.90f) percentage = 65 + (int)(((batteryVoltage - 3.90f) / 0.10f) * 15.0f);
//     else if (batteryVoltage >= 3.80f) percentage = 45 + (int)(((batteryVoltage - 3.80f) / 0.10f) * 20.0f);
//     else if (batteryVoltage >= 3.70f) percentage = 25 + (int)(((batteryVoltage - 3.70f) / 0.10f) * 20.0f);
//     else if (batteryVoltage >= 3.60f) percentage = 10 + (int)(((batteryVoltage - 3.60f) / 0.10f) * 15.0f);
//     else if (batteryVoltage >= 3.30f) percentage = (int)(((batteryVoltage - 3.30f) / 0.30f) * 10.0f);
//     else percentage = 0;

//     if (percentage > 100) percentage = 100;
//     if (percentage < 0) percentage = 0;

//     digitalWrite(VBAT_ENABLE, HIGH);  // divider band karke leakage current bachao

//     Serial.printf(
//         "[BATTERY] Raw ADC: %.1f | Battery: %.2fV | %d%%\n",
//         rawValue, batteryVoltage, percentage
//     );

//     return (uint8_t)percentage;
// }


// // ================================================================
// // BLE CONNECT / DISCONNECT CALLBACKS
// // ================================================================

// void connect_callback(uint16_t conn_handle)
// {
//     deviceConnected = true;
//     activeConnHandle = conn_handle;
//     connectTimestamp = millis();
//     mtuDebugPrinted = false;
//     Serial.println("Client Connected");

//     // APK khud MTU request nahi karta toh yahan se proactively maango,
//     // warna default 23-byte MTU par 180-byte audio notify() silently
//     // fail ho jaata hai.
//     BLEConnection* conn = Bluefruit.Connection(conn_handle);
//     if (conn != NULL)
//     {
//         conn->requestMtuExchange(247);
//         conn->requestDataLengthUpdate();
//         Serial.println("Requested MTU exchange (247) + data length update.");
//     }
// }

// void disconnect_callback(uint16_t conn_handle, uint8_t reason)
// {
//     deviceConnected = false;
//     activeConnHandle = BLE_CONN_HANDLE_INVALID;
//     Serial.println("Client Disconnected");
//     // Bluefruit.Advertising.restartOnDisconnect(true) already restarts
//     // advertising automatically — koi manual call ki zaroorat nahi.
// }


// // ================================================================
// // TEXT / APK CALLBACK
// // ================================================================

// void text_write_callback(uint16_t conn_hdl, BLECharacteristic* chr, uint8_t* data, uint16_t len)
// {
//     if (len == 0) return;

//     // nRF52 core ke WString.h mein String(const char*, length) overload
//     // nahi hai (ESP32 core mein hota hai), isliye pehle null-terminated
//     // buffer banao.
//     char buf[65];
//     size_t copyLen = (len < sizeof(buf) - 1) ? len : (sizeof(buf) - 1);
//     memcpy(buf, data, copyLen);
//     buf[copyLen] = '\0';

//     String value(buf);
//     value.trim();

//     Serial.print("BLE command received: [");
//     Serial.print(value);
//     Serial.println("]");

//     if (value.equalsIgnoreCase("SLEEP"))
//     {
//         Serial.println("SLEEP command received.");
//         if (!lowPowerMode)
//         {
//             lowPowerMode = true;
//             powerTransitionPending = true;
//             Serial.println("Entering low-power mode...");
//         }
//         return;
//     }

//     if (value.equalsIgnoreCase("WAKE"))
//     {
//         Serial.println("WAKE command received.");
//         if (lowPowerMode)
//         {
//             lowPowerMode = false;
//             wakeRequested = true;
//             Serial.println("Leaving low-power mode...");
//         }
//         return;
//     }

//     Serial.print("Transcription Update: ");
//     Serial.println(value.c_str());
// }


// // ================================================================
// // FAST PAIR - KEY BASED PAIRING
// // ================================================================

// void keybased_pairing_write_callback(uint16_t conn_hdl, BLECharacteristic* chr, uint8_t* data, uint16_t len)
// {
//     if (!fastPairKeyLoaded)
//     {
//         Serial.println("ERROR: Fast Pair key not loaded.");
//         return;
//     }

//     Serial.printf("KeyBasedPairing write received, %d bytes\n", len);

//     if (len < (16 + 65))
//     {
//         Serial.println("ERROR: Unexpected payload length.");
//         return;
//     }

//     const uint8_t* encryptedRequest = data;
//     const uint8_t* peerPublicKey = data + 16;
//     size_t peerPubLen = 65;

//     uint8_t sharedSecret[32];
//     size_t sharedLen = 0;

//     if (!derive_shared_secret(peerPublicKey, peerPubLen, sharedSecret, &sharedLen))
//     {
//         Serial.println("ERROR: ECDH failed.");
//         return;
//     }

//     uint8_t aesKey[32];
//     sha256_hash(sharedSecret, sharedLen, aesKey);

//     uint8_t decrypted[16];
//     aes_ecb_decrypt(aesKey, encryptedRequest, decrypted);

//     Serial.print("Decrypted request type byte: 0x");
//     Serial.println(decrypted[0], HEX);

//     uint8_t response[16] = {0};
//     response[0] = 0x01;

//     uint8_t encryptedResponse[16];
//     aes_ecb_encrypt(aesKey, response, encryptedResponse);

//     pKeyBasedPairingChar.notify(encryptedResponse, 16);

//     Serial.println("Key-based Pairing response sent.");
// }


// // ================================================================
// // FAST PAIR - PASSKEY
// // ================================================================

// void passkey_write_callback(uint16_t conn_hdl, BLECharacteristic* chr, uint8_t* data, uint16_t len)
// {
//     Serial.printf("Passkey characteristic write, %d bytes\n", len);
// }


// // ================================================================
// // FAST PAIR - ACCOUNT KEY
// // ================================================================

// void accountkey_write_callback(uint16_t conn_hdl, BLECharacteristic* chr, uint8_t* data, uint16_t len)
// {
//     if (len != 16)
//     {
//         Serial.println("ERROR: Unexpected Account Key length.");
//         return;
//     }

//     Serial.println("Account Key received, storing to InternalFS.");

//     InternalFS.begin();
//     File file(InternalFS);
//     file.open("/fp_account0.bin", FILE_O_WRITE);
//     file.write(data, 16);
//     file.close();
// }


// // ================================================================
// // PDM MIC SETUP (I2S ki jagah — onboard MP34DT05)
// // ================================================================

// // Staging buffer: PDM.available() har callback mein alag-alag amount
// // return karta hai (kabhi kam, kabhi zyada). Pehle hum jo bhi mila
// // wahi ek variable-length "chunk" bana kar BLE pe bhej dete the — iska
// // matlab har BLE packet mein audio ki duration alag-alag hoti thi.
// // Agar receiving app fixed-duration frames maan kar play karta hai, to
// // yehi cheez "kabhi fast kabhi slow" drift paida karti hai.
// //
// // Fix: samples ko yahan accumulate karo, aur sirf poore CHUNK_SIZE
// // (fixed 512 bytes = exactly 16ms @ 16kHz mono) ke frame hi queue
// // mein daalo. Bacha hua partial data agle callback ke liye rakha
// // jaata hai.
// static uint8_t pdmStagingBuffer[CHUNK_SIZE];
// static size_t  pdmStagingLen = 0;

// void onPDMdata()
// {
//     int bytesAvailable = PDM.available();
//     if (bytesAvailable <= 0) return;

//     if (bytesAvailable > (int)sizeof(pdmRawBuffer))
//     {
//         bytesAvailable = sizeof(pdmRawBuffer);
//     }

//     PDM.read(pdmRawBuffer, bytesAvailable);

//     if (lowPowerMode || !pdmRunning)
//     {
//         pdmStagingLen = 0;   // stale audio ko discard karo, mismatch na ho
//         return;
//     }

//     const uint8_t* src = (const uint8_t*)pdmRawBuffer;
//     size_t srcLen = (size_t)bytesAvailable;
//     size_t srcOffset = 0;

//     while (srcOffset < srcLen)
//     {
//         size_t spaceLeft = CHUNK_SIZE - pdmStagingLen;
//         size_t copyNow = (srcLen - srcOffset < spaceLeft)
//                          ? (srcLen - srcOffset)
//                          : spaceLeft;

//         memcpy(pdmStagingBuffer + pdmStagingLen, src + srcOffset, copyNow);
//         pdmStagingLen += copyNow;
//         srcOffset += copyNow;

//         if (pdmStagingLen == CHUNK_SIZE)
//         {
//             AudioChunk chunk;
//             chunk.len = CHUNK_SIZE;
//             chunk.captureUs = micros();   // asli mic timing yahin record hoti hai
//             memcpy(chunk.data, pdmStagingBuffer, CHUNK_SIZE);
//             pdmStagingLen = 0;

//             if (audioQueue != NULL)
//             {
//                 // PDM callback FreeRTOS task-context mein chalta hai
//                 // (ISR nahi), isliye normal xQueueSend safe hai.
//                 if (xQueueSend(audioQueue, &chunk, 0) != pdTRUE)
//                 {
//                     // Queue bhari hai — sabse purana chunk drop karke
//                     // is naye ko jagah do, taaki latency badhti na
//                     // jaaye (bacha hua backlog hi "fast catch-up" wala
//                     // symptom deta hai).
//                     AudioChunk discard;
//                     xQueueReceive(audioQueue, &discard, 0);
//                     xQueueSend(audioQueue, &chunk, 0);
//                 }
//             }
//         }
//     }
// }

// bool setup_pdm()
// {
//     Serial.println("Starting PDM mic...");

//     pdmStagingLen = 0;   // purana partial-frame data kabhi carry na ho

//     PDM.onReceive(onPDMdata);
//     PDM.setBufferSize(CHUNK_SIZE);

//     if (!PDM.begin(1, SAMPLE_RATE))   // mono, 16 kHz
//     {
//         Serial.println("PDM init failed!");
//         pdmRunning = false;
//         return false;
//     }

//     pdmRunning = true;
//     Serial.println("PDM mic started.");
//     return true;
// }

// void stop_pdm()
// {
//     if (!pdmRunning) return;

//     Serial.println("Stopping PDM mic for low power...");
//     PDM.end();
//     pdmRunning = false;
//     Serial.println("PDM mic stopped.");
// }


// // ================================================================
// // BLE SETUP
// // ================================================================

// void setup_ble()
// {
//     // IMPORTANT: nRF52/Bluefruit default ATT MTU is only 23 bytes
//     // (~20 bytes usable payload). ESP32 code used
//     // BLEDevice::setMTU(247) — yeh uska equivalent hai. Isko
//     // Bluefruit.begin() se PEHLE call karna zaroori hai.
//     // Adafruit ke apne streaming/high-throughput examples mein yeh call
//     // hamesha configPrphConn se PEHLE hoti hai — bina iske SoftDevice
//     // zyada bandwidth ke liye internal buffers reserve nahi karta, aur
//     // MTU 247 negotiate hone ke baad bhi actual throughput chhota rehta
//     // hai. Yeh maine pehle miss kar diya tha.
//     Bluefruit.configPrphBandwidth(BANDWIDTH_MAX);

//     Bluefruit.configPrphConn(
//         247,                                  // max MTU we'll support
//         BLE_GAP_EVENT_LENGTH_MIN,
//         20,                                   // bigger HVN notify queue (was: default ~5)
//         1                                     // max peripheral connections
//     );

//     // Audio streaming ke liye tight connection interval maangna zaroori
//     // hai — agar phone slow/default interval par settle ho jaaye
//     // (Android kabhi kabhi 30-50ms default use karta hai), to BLE radio
//     // ko itni baar airtime hi nahi milti ki 32KB/sec audio real-time
//     // mein nikal sake, aur queue peeche jama hoti jaati hai. Ye sirf
//     // hamari "preference" hai — phone final interval decide karta hai.
//     Bluefruit.Periph.setConnInterval(6, 12); // 7.5ms - 15ms

//     // NOTE: original ESP32 code kabhi connection interval ya PHY force
//     // nahi karta tha — sirf default negotiation par chalta tha. Yahan
//     // bhi wahi rakha hai; central (phone) jo bhi interval propose kare
//     // wahi accept karte hain, taaki koi renegotiation instability na ho.

//     Bluefruit.begin();
//     Bluefruit.setTxPower(4);
//     Bluefruit.setName("Aura Pendant");

//     Bluefruit.Periph.setConnectCallback(connect_callback);
//     Bluefruit.Periph.setDisconnectCallback(disconnect_callback);

//     // ------------------------------------------------------------
//     // CUSTOM SERVICE
//     // ------------------------------------------------------------

//     customService.begin();

//     pAudioCharacteristic.setProperties(CHR_PROPS_NOTIFY);
//     pAudioCharacteristic.setPermission(SECMODE_OPEN, SECMODE_NO_ACCESS);
//     pAudioCharacteristic.setMaxLen(AUDIO_CHUNK_PAYLOAD);
//     pAudioCharacteristic.begin();

//     pTextCharacteristic.setProperties(CHR_PROPS_WRITE);
//     pTextCharacteristic.setPermission(SECMODE_NO_ACCESS, SECMODE_OPEN);
//     pTextCharacteristic.setMaxLen(64);
//     pTextCharacteristic.setWriteCallback(text_write_callback);
//     pTextCharacteristic.begin();

//     // ------------------------------------------------------------
//     // BATTERY SERVICE (Adafruit built-in helper — 0x180F/0x2A19)
//     // ------------------------------------------------------------

//     blebas.begin();
//     blebas.write(getBatteryPercentage());

//     // ------------------------------------------------------------
//     // FAST PAIR SERVICE
//     // ------------------------------------------------------------

//     fastPairService.begin();

//     pModelIdChar.setProperties(CHR_PROPS_READ);
//     pModelIdChar.setPermission(SECMODE_OPEN, SECMODE_NO_ACCESS);
//     pModelIdChar.setFixedLen(3);
//     pModelIdChar.begin();
//     pModelIdChar.write(MODEL_ID, 3);

//     pKeyBasedPairingChar.setProperties(CHR_PROPS_WRITE | CHR_PROPS_NOTIFY);
//     pKeyBasedPairingChar.setPermission(SECMODE_OPEN, SECMODE_OPEN);
//     pKeyBasedPairingChar.setMaxLen(81);
//     pKeyBasedPairingChar.setWriteCallback(keybased_pairing_write_callback);
//     pKeyBasedPairingChar.begin();

//     pPasskeyChar.setProperties(CHR_PROPS_WRITE | CHR_PROPS_NOTIFY);
//     pPasskeyChar.setPermission(SECMODE_OPEN, SECMODE_OPEN);
//     pPasskeyChar.setMaxLen(16);
//     pPasskeyChar.setWriteCallback(passkey_write_callback);
//     pPasskeyChar.begin();

//     pAccountKeyChar.setProperties(CHR_PROPS_WRITE);
//     pAccountKeyChar.setPermission(SECMODE_NO_ACCESS, SECMODE_OPEN);
//     pAccountKeyChar.setMaxLen(16);
//     pAccountKeyChar.setWriteCallback(accountkey_write_callback);
//     pAccountKeyChar.begin();

//     // ------------------------------------------------------------
//     // ADVERTISING
//     // ------------------------------------------------------------

//     Bluefruit.Advertising.addFlags(BLE_GAP_ADV_FLAGS_LE_ONLY_GENERAL_DISC_MODE);

//     // Fast Pair service-data: type 0x16, UUID16 (LE) + Model ID (3 bytes)
//     uint8_t fpAdvData[6];
//     fpAdvData[0] = (uint8_t)(FASTPAIR_SERVICE_UUID_16 & 0xFF);
//     fpAdvData[1] = (uint8_t)(FASTPAIR_SERVICE_UUID_16 >> 8);
//     fpAdvData[2] = MODEL_ID[0];
//     fpAdvData[3] = MODEL_ID[1];
//     fpAdvData[4] = MODEL_ID[2];
//     Bluefruit.Advertising.addData(BLE_GAP_AD_TYPE_SERVICE_DATA, fpAdvData, 5);

//     Bluefruit.Advertising.addTxPower();
//     Bluefruit.Advertising.addService(customService);

//     // FIX: Device name "Aura Pendant" show nahi ho raha tha kyunki
//     // main advertising packet ki 31-byte limit already flags + Fast
//     // Pair service-data + TX power + custom 128-bit service UUID se
//     // hi bhar chuki thi — naam ke liye koi jagah bachi hi nahi thi,
//     // isliye woh silently drop ho jaata tha aur scanner "Unknown
//     // Device" dikhata tha. Scan response packet ka apna alag 31-byte
//     // budget hota hai, isliye naam wahan daal rahe hain.
//     Bluefruit.ScanResponse.addName();

//     Bluefruit.Advertising.restartOnDisconnect(true);
//     Bluefruit.Advertising.setInterval(32, 244);
//     Bluefruit.Advertising.setFastTimeout(30);
//     Bluefruit.Advertising.start(0);

//     Serial.println("Advertising and Services loaded successfully.");
// }


// // ================================================================
// // BLE SEND TASK (audio queue -> notify, same as original)
// // ================================================================

// // CHUNK_SIZE (512 bytes) = 256 samples @ 16kHz mono 16-bit = bilkul
// // 16ms ka audio. Ye chunk kitni bhi tezi se BLE radio bhej sakta ho,
// // use HAMESHA 16ms ke fasle par hi "release" karna hai — warna jab
// // radio free hota hai (fast) toh burst chala jaata hai aur jab busy
// // hota hai (slow) toh gap aa jaata hai, jo exactly "kabhi slow kabhi
// // fast" wala symptom deta hai. Yehi cheez ESP32 wale code mein
// // blocking I2S read + per-fragment delay naturally kar rahi thi.
// // Fallback duration agar kabhi timestamp available na ho (first chunk,
// // ya koi anomaly) — nominal 16kHz assumption, sirf as a safety default.
// #define CHUNK_DURATION_MS  (uint32_t)((CHUNK_SIZE / 2) * 1000UL / SAMPLE_RATE)

// // Kitna bhi ho jaaye, ek chunk ka gap itna kam ya itna zyada realistically
// // nahi ho sakta — agar timestamp se calculate kiya gap in bounds se bahar
// // nikle (jaise low-power wake ke turant baad, ya koi glitch), to hum
// // fallback duration use karte hain taaki koi ajeeb bahut lamba wait ya
// // zero-wait na ho jaaye.
// #define MIN_SANE_GAP_MS  8
// #define MAX_SANE_GAP_MS  40

// static uint32_t nextChunkDueMs = 0;
// static uint32_t lastCaptureUs = 0;
// static bool     haveLastCapture = false;

// void bleSendTask(void* pvParameters)
// {
//     AudioChunk chunk;

//     for (;;)
//     {
//         if (xQueueReceive(audioQueue, &chunk, pdMS_TO_TICKS(100)) == pdTRUE)
//         {
//             if (lowPowerMode) continue;
//             if (!deviceConnected) continue;

//             // --------------------------------------------------------
//             // REAL-TIME PACING: fixed 16ms maan lene ki jagah, mic ne
//             // asli mein is chunk aur pichle chunk ke beech kitna waqt
//             // liya tha (captureUs se), wahi gap yahan replay karo. Ye
//             // BLE/SoftDevice scheduling jitter ko bhi automatically
//             // absorb kar leta hai, kyunki hum "jaisa record hua waisa
//             // hi bhej rahe hain" — koi idealized assumption nahi.
//             // --------------------------------------------------------
//             uint32_t gapMs = CHUNK_DURATION_MS;   // safe default

//             if (haveLastCapture)
//             {
//                 uint32_t gapUs = chunk.captureUs - lastCaptureUs;  // wraparound-safe (unsigned)
//                 uint32_t candidateMs = gapUs / 1000UL;

//                 if (candidateMs >= MIN_SANE_GAP_MS && candidateMs <= MAX_SANE_GAP_MS)
//                 {
//                     gapMs = candidateMs;
//                 }
//                 // warna fallback (CHUNK_DURATION_MS) hi use hoga —
//                 // jaise low-power se wake hone ke baad ka pehla chunk.
//             }

//             lastCaptureUs = chunk.captureUs;
//             haveLastCapture = true;

//             uint32_t now = millis();

//             if (nextChunkDueMs == 0)
//             {
//                 nextChunkDueMs = now;   // pehla chunk turant bhejo
//             }

//             if (now < nextChunkDueMs)
//             {
//                 vTaskDelay(pdMS_TO_TICKS(nextChunkDueMs - now));
//             }
//             else if (now > nextChunkDueMs + 100)
//             {
//                 // Agar kisi wajah se (BLE disconnect glitch, PDM
//                 // restart, wgera) hum 100ms se zyada peeche reh gaye,
//                 // to purana schedule chhodo aur "abhi" se dobara shuru
//                 // karo — warna hum hamesha ke liye peeche hi rahenge
//                 // aur delay() calls jama hote jaate.
//                 nextChunkDueMs = now;
//             }

//             // --------------------------------------------------------
//             // FRAGMENTATION: is chunk ke andar fragments jitni jaldi
//             // ho sake bhejo (koi per-fragment delay nahi) — pacing
//             // sirf chunk-level par hai, fragment-level par nahi.
//             // --------------------------------------------------------
//             size_t maxPayload = AUDIO_CHUNK_PAYLOAD;

//             BLEConnection* conn = Bluefruit.Connection(activeConnHandle);
//             if (conn != NULL)
//             {
//                 uint16_t mtu = conn->getMtu();
//                 size_t usable = (mtu > 3) ? (size_t)(mtu - 3) : 20;
//                 if (usable < maxPayload) maxPayload = usable;
//             }
//             else
//             {
//                 maxPayload = 20;   // safe fallback = default un-negotiated MTU
//             }

//             size_t offset = 0;

//             while (offset < chunk.len)
//             {
//                 if (!deviceConnected || lowPowerMode) break;

//                 size_t currentLen =
//                     (chunk.len - offset < maxPayload)
//                     ? (chunk.len - offset)
//                     : maxPayload;

//                 bool sent = pAudioCharacteristic.notify(chunk.data + offset, currentLen);

//                 if (!sent)
//                 {
//                     // BLE stack ka internal HVN queue temporarily bhara
//                     // hai — backpressure hai, error nahi. Wahi fragment
//                     // dobara try karo, data kabhi drop mat karo.
//                     vTaskDelay(pdMS_TO_TICKS(2));
//                     continue;
//                 }

//                 offset += currentLen;
//             }

//             // Agla chunk uske ASLI recorded gap (gapMs) ke baad hi
//             // release hoga — chahe upar wala poora chunk 2ms mein
//             // nikal gaya ho ya 10ms mein. Ye fixed assumption ki
//             // jagah replay real capture timing use karta hai.
//             nextChunkDueMs += gapMs;
//         }
//     }
// }


// // ================================================================
// // TOUCH SLEEP / WAKE
// // ================================================================

// void configureTouchWakeup()
// {
//     pinMode(TOUCH_PIN, INPUT);
//     Serial.println("Touch pin configured (D1). SoftDevice auto-wakes on GPIO activity.");
// }

// void handleTouchControl()
// {
//     bool touched = (digitalRead(TOUCH_PIN) == TOUCH_ACTIVE);
//     unsigned long now = millis();

//     if (!touchWakeArmed)
//     {
//         if (!touched)
//         {
//             touchWakeArmed = true;
//             Serial.println("Touch released. Wake touch armed.");
//         }
//         return;
//     }

//     if (!touched) return;
//     if (now - lastTouchEvent < TOUCH_DEBOUNCE_MS) return;

//     lastTouchEvent = now;

//     if (!lowPowerMode)
//     {
//         Serial.println("TOUCH -> SLEEP");
//         lowPowerMode = true;
//         powerTransitionPending = true;
//         touchWakeArmed = false;
//     }
//     else
//     {
//         Serial.println("TOUCH -> WAKE");
//         lowPowerMode = false;
//         wakeRequested = true;
//         touchWakeArmed = false;
//     }
// }


// // ================================================================
// // LED BREATHING EFFECT
// // ================================================================

// void updateLedBreathing()
// {
//     if (lowPowerMode)
//     {
//         writeLed(0);
//         return;
//     }

//     unsigned long now = millis();
//     if (now - lastLedUpdate < LED_FADE_INTERVAL) return;
//     lastLedUpdate = now;

//     ledBrightness += ledFadeAmount;

//     if (ledBrightness >= 255)
//     {
//         ledBrightness = 255;
//         ledFadeAmount = -5;
//     }
//     else if (ledBrightness <= 0)
//     {
//         ledBrightness = 0;
//         ledFadeAmount = 5;
//     }

//     writeLed(ledBrightness);
// }


// // ================================================================
// // ENTER / EXIT LOW POWER
// // ================================================================

// void enterLowPowerMode()
// {
//     Serial.println("================================");
//     Serial.println("ENTERING LOW POWER MODE");
//     Serial.println("================================");

//     if (bleSendTaskHandle != NULL) vTaskSuspend(bleSendTaskHandle);
//     if (audioQueue != NULL) xQueueReset(audioQueue);

//     stop_pdm();

//     writeLed(0);

//     Serial.println("PDM mic released.");
//     Serial.println("BLE remains active.");
//     Serial.println("SoftDevice automatic sleep will now take over.");

//     powerTransitionPending = false;
// }

// void exitLowPowerMode()
// {
//     Serial.println("================================");
//     Serial.println("EXITING LOW POWER MODE");
//     Serial.println("================================");

//     setup_pdm();

//     if (bleSendTaskHandle != NULL) vTaskResume(bleSendTaskHandle);

//     writeLed(0);
//     ledBrightness = 0;
//     ledFadeAmount = 5;

//     Serial.println("PDM mic restarted.");
//     Serial.println("Normal operation restored.");

//     wakeRequested = false;
// }


// // ================================================================
// // SETUP
// // ================================================================

// void setup()
// {
//     Serial.begin(115200);
//     delay(500);

//     Serial.println();
//     Serial.println("================================");
//     Serial.println("AURA PENDANT (XIAO nRF52840 Sense)");
//     Serial.println("BLE + PDM AUDIO + BATTERY");
//     Serial.println("APK LOW-POWER CONTROL");
//     Serial.println("================================");

//     // ------------------------------------------------------------
//     // LED
//     // ------------------------------------------------------------

//     pinMode(LED_PIN, OUTPUT);
//     writeLed(0);
//     ledBrightness = 0;
//     ledFadeAmount = 5;

//     // ------------------------------------------------------------
//     // TOUCH
//     // ------------------------------------------------------------

//     configureTouchWakeup();
//     delay(1000);

//     // ------------------------------------------------------------
//     // ADC
//     // ------------------------------------------------------------

//     pinMode(VBAT_ENABLE, OUTPUT);
//     digitalWrite(VBAT_ENABLE, HIGH);   // start disabled
//     analogReadResolution(12);          // 0-4095, ESP32 code ke jaisa

//     // ------------------------------------------------------------
//     // RANDOM SEED (uECC RNG ke liye)
//     // ------------------------------------------------------------

//     randomSeed(analogRead(PIN_VBAT) ^ micros());
//     uECC_set_rng(&uecc_rng);

//     // ------------------------------------------------------------
//     // FAST PAIR KEY
//     // ------------------------------------------------------------

//     fastPairKeyLoaded = load_fastpair_key();

//     // ------------------------------------------------------------
//     // BATTERY FILTER INIT
//     // ------------------------------------------------------------

//     Serial.println("Initializing battery filter...");
//     for (int i = 0; i < FILTER_SAMPLES; i++)
//     {
//         getBatteryPercentage();
//         delay(10);
//     }

//     // ------------------------------------------------------------
//     // PDM MIC
//     // ------------------------------------------------------------

//     setup_pdm();

//     // ------------------------------------------------------------
//     // BLE
//     // ------------------------------------------------------------

//     setup_ble();

//     // ------------------------------------------------------------
//     // AUDIO QUEUE
//     // ------------------------------------------------------------

//     audioQueue = xQueueCreate(24, sizeof(AudioChunk));
//     if (audioQueue == NULL)
//     {
//         Serial.println("ERROR: Audio queue creation failed!");
//     }

//     // ------------------------------------------------------------
//     // BLE SEND TASK
//     // (PDM capture ka apna task nahi chahiye — onPDMdata() callback
//     //  hi seedha queue mein data daal deta hai)
//     // ------------------------------------------------------------

//     xTaskCreate(
//         bleSendTask,
//         "ble_send",
//         4096,
//         NULL,
//         1,
//         &bleSendTaskHandle
//     );

//     Serial.println();
//     Serial.println("================================");
//     Serial.println("LIVE STREAMING MODE READY");
//     Serial.println("APK / TOUCH POWER CONTROL:");
//     Serial.println("  SLEEP -> Low Power Mode");
//     Serial.println("  WAKE  -> Normal Mode");
//     Serial.println("  TOUCH -> Toggle Sleep/Wake");
//     Serial.println("================================");
// }


// // ================================================================
// // LOOP
// // ================================================================

// void loop()
// {
//     unsigned long currentMillis = millis();

//     handleTouchControl();
//     updateLedBreathing();

//     // Connect hone ke turant baad (3 sec) MTU print kar do — battery
//     // cycle (10 sec) ka wait mat karo, taaki Serial Monitor mein
//     // turant dikh jaaye ki negotiation ho paayi ya nahi.
//     if (deviceConnected && !mtuDebugPrinted && (currentMillis - connectTimestamp > 3000))
//     {
//         BLEConnection* mtuConn = Bluefruit.Connection(activeConnHandle);
//         if (mtuConn != NULL)
//         {
//             Serial.println("================================");
//             Serial.printf("[DEBUG] Negotiated MTU after connect: %d bytes\n", mtuConn->getMtu());
//             Serial.println("================================");
//             mtuDebugPrinted = true;
//         }
//     }

//     if (lowPowerMode && powerTransitionPending)
//     {
//         enterLowPowerMode();
//     }

//     if (!lowPowerMode && wakeRequested)
//     {
//         exitLowPowerMode();
//     }

//     if (currentMillis - lastBatteryCheck >= BATTERY_INTERVAL)
//     {
//         lastBatteryCheck = currentMillis;

//         uint8_t batPercent = getBatteryPercentage();

//         if (deviceConnected)
//         {
//             blebas.write(batPercent);
//             blebas.notify(batPercent);
//             Serial.println("Battery level notified to client.");

//             BLEConnection* dbgConn = Bluefruit.Connection(activeConnHandle);
//             if (dbgConn != NULL)
//             {
//                 Serial.printf("[DEBUG] Current negotiated MTU: %d bytes\n", dbgConn->getMtu());
//             }
//         }
//     }

//     if (lowPowerMode)
//     {
//         // Manual light-sleep call ki zaroorat nahi — SoftDevice khud
//         // idle time mein CPU ko sleep karwa deta hai jab BLE stack
//         // ready hota hai. Hum sirf loop ko relax karte hain.
//         delay(100);
//         return;
//     }

//     delay(10);
// }








//mai chahta ju ki jb mai battery charge karu to ek indicator breath ho ur jb full charge ho jaye to continuasly jle ur jaise hi charge se htau to led off ho jaye . jo mere code me led hai usko usko mt use kro koi ur use kro























// #include <Arduino.h>
// #include <bluefruit.h>
// #include <PDM.h>

// #include <Adafruit_LittleFS.h>
// #include <InternalFileSystem.h>
// using namespace Adafruit_LittleFS_Namespace;

// #include <Crypto.h>
// #include <SHA256.h>
// #include <AES.h>
// #include <uECC.h>


// // ================================================================
// // CUSTOM BLE SERVICE (audio + text) — same UUIDs as original
// // ================================================================

// #define SERVICE_UUID   "12345678-1234-1234-1234-123456789abc"
// #define AUDIO_UUID     "12345678-1234-1234-1234-123456789abd"
// #define TEXT_UUID      "12345678-1234-1234-1234-123456789abe"

// BLEService        customService(SERVICE_UUID);
// BLECharacteristic pAudioCharacteristic(AUDIO_UUID);
// BLECharacteristic pTextCharacteristic(TEXT_UUID);

// volatile bool deviceConnected = false;
// volatile uint16_t activeConnHandle = BLE_CONN_HANDLE_INVALID;
// volatile unsigned long connectTimestamp = 0;
// volatile bool mtuDebugPrinted = false;


// // ================================================================
// // AUDIO
// // ================================================================

// #define AUDIO_CHUNK_PAYLOAD 90


// // ================================================================
// // BATTERY SERVICE (Adafruit's built-in Battery Service helper)
// // ================================================================

// BLEBas blebas;

// // XIAO nRF52840 (Sense) onboard battery-read pin + enable pin.
// // VBAT_ENABLE must be pulled LOW to close the resistor-divider
// // read circuit before analogRead(PIN_VBAT).
// #ifndef PIN_VBAT
// #define PIN_VBAT P0_31
// #endif
// #ifndef VBAT_ENABLE
// #define VBAT_ENABLE P0_14  // some cores name this P0_14 / VBAT_ENABLE
// #endif

// unsigned long lastBatteryCheck = 0;
// const unsigned long BATTERY_INTERVAL = 10000;


// // ================================================================
// // BATTERY FILTER
// // ================================================================

// #define FILTER_SAMPLES 30
// uint16_t adcSamplesHistory[FILTER_SAMPLES] = {0};
// int historyIndex = 0;
// bool historyFull = false;


// // ================================================================
// // GOOGLE FAST PAIR
// // ================================================================

// #define FASTPAIR_SERVICE_UUID_16   0xFE2C

// #define MODEL_ID_CHAR_UUID \
//         "FE2C1233-8366-4814-8EB0-01DE32100BEA"

// #define KEYBASED_PAIRING_CHAR_UUID \
//         "FE2C1234-8366-4814-8EB0-01DE32100BEA"

// #define PASSKEY_CHAR_UUID \
//         "FE2C1235-8366-4814-8EB0-01DE32100BEA"

// #define ACCOUNTKEY_CHAR_UUID \
//         "FE2C1236-8366-4814-8EB0-01DE32100BEA"

// const uint8_t MODEL_ID[3] = { 0x23, 0xD0, 0xBB };

// BLEService        fastPairService(FASTPAIR_SERVICE_UUID_16);
// BLECharacteristic pModelIdChar(MODEL_ID_CHAR_UUID);
// BLECharacteristic pKeyBasedPairingChar(KEYBASED_PAIRING_CHAR_UUID);
// BLECharacteristic pPasskeyChar(PASSKEY_CHAR_UUID);
// BLECharacteristic pAccountKeyChar(ACCOUNTKEY_CHAR_UUID);

// #define ANTISPOOF_PRIVKEY_LEN 32
// uint8_t antiSpoofingPrivateKey[ANTISPOOF_PRIVKEY_LEN];
// bool fastPairKeyLoaded = false;


// // ================================================================
// // PDM MICROPHONE (onboard MP34DT05, INMP441 ki jagah)
// // ================================================================

// #define SAMPLE_RATE   16000
// #define CHUNK_SIZE    512     // bytes (256 x int16 samples)

// struct AudioChunk
// {
//     uint8_t data[CHUNK_SIZE];
//     size_t len;
//     uint32_t captureUs;   // micros() jab ye chunk poora hua tha (real mic timing)
// };

// QueueHandle_t audioQueue = NULL;
// TaskHandle_t  bleSendTaskHandle = NULL;

// static int16_t pdmRawBuffer[CHUNK_SIZE / 2];
// volatile bool pdmRunning = false;


// // ================================================================
// // POWER MANAGEMENT
// // ================================================================

// volatile bool lowPowerMode = false;
// volatile bool powerTransitionPending = false;
// volatile bool wakeRequested = false;

// // NOTE: nRF52840 ke saath jab BLE SoftDevice active hota hai, CPU
// // automatically har idle moment par sleep (WFE) mein chala jaata hai —
// // ESP32 ke esp_pm_configure()/light-sleep jaisa manual config karne ki
// // zaroorat nahi. Hum sirf audio/PDM peripheral ko on/off karke power
// // bachate hain, jaisa neeche enterLowPowerMode()/exitLowPowerMode() mein
// // hai.


// // ================================================================
// // TOUCH CONTROL
// // ================================================================

// #define TOUCH_PIN D1        // TTP223 OUT -> XIAO D1 se connect karein
// #define TOUCH_ACTIVE HIGH

// volatile bool touchWakeArmed = true;
// unsigned long lastTouchEvent = 0;
// const unsigned long TOUCH_DEBOUNCE_MS = 300;


// // ================================================================
// // LED
// // ================================================================

// // XIAO nRF52840 Sense ka onboard LED (LED_BUILTIN) active-LOW hota hai.
// #define LED_PIN D2
// #define LED_ACTIVE_LOW false


// int ledBrightness = -10;
// int ledFadeAmount = 5;
// unsigned long lastLedUpdate = 0;
// const unsigned long LED_FADE_INTERVAL = 100;

// void writeLed(int brightness)
// {
//     int duty = LED_ACTIVE_LOW ? (255 - brightness) : brightness;
//     analogWrite(LED_PIN, duty);
// }


// // ================================================================
// // CHARGING STATUS LED (D3)
// // ================================================================
// #define CHG_LED_PIN   D3
// #define CHG_STAT_PIN  NRF_GPIO_PIN_MAP(0, 17)   // BQ25101 STAT: LOW = Charging, HIGH = Full/Idle
// #define CHG_CTRL_PIN  NRF_GPIO_PIN_MAP(0, 13)   // BQ25101 CHG_CTRL: HIGH = Fast Charge, LOW = Std Charge

// int chgLedBrightness = 0;
// int chgLedFadeAmount = 5;
// unsigned long lastChgLedUpdate = 0;

// void writeChgLed(int brightness)
// {
//     analogWrite(CHG_LED_PIN, brightness);
// }


// // ================================================================
// // FAST PAIR KEY STORAGE (InternalFS ki jagah ESP32 ke Preferences ki)
// // ================================================================

// void provision_fastpair_key(const uint8_t* key, size_t len)
// {
//     InternalFS.begin();

//     File file(InternalFS);
//     file.open("/fp_priv.bin", FILE_O_WRITE);
//     file.write(key, len);
//     file.close();

//     Serial.println("Fast Pair private key stored in InternalFS.");
// }

// bool load_fastpair_key()
// {
//     InternalFS.begin();

//     File file(InternalFS);
//     if (!file.open("/fp_priv.bin", FILE_O_READ))
//     {
//         Serial.println("WARNING: Fast Pair key not provisioned yet.");
//         return false;
//     }

//     int32_t n = file.read(antiSpoofingPrivateKey, ANTISPOOF_PRIVKEY_LEN);
//     file.close();

//     if (n != ANTISPOOF_PRIVKEY_LEN)
//     {
//         Serial.println("WARNING: Fast Pair key length mismatch.");
//         return false;
//     }

//     return true;
// }


// // ================================================================
// // CRYPTO - ECDH (micro-ecc, secp256r1) — mbedtls ecdh ki jagah
// // ================================================================

// static int uecc_rng(uint8_t* dest, unsigned size)
// {
//     for (unsigned i = 0; i < size; i++)
//     {
//         dest[i] = (uint8_t)random(0, 256);
//     }
//     return 1;
// }

// bool derive_shared_secret(
//     const uint8_t* peerPublicKey65,  // 0x04 || X(32) || Y(32) format
//     size_t peerPubLen,
//     uint8_t* sharedSecretOut,        // 32 bytes out
//     size_t* outLen
// )
// {
//     if (peerPubLen != 65 || peerPublicKey65[0] != 0x04)
//     {
//         Serial.println("ECDH: unexpected public key format");
//         return false;
//     }

//     // micro-ecc wants raw X||Y (64 bytes), no 0x04 prefix.
//     const uint8_t* rawXY = peerPublicKey65 + 1;

//     const struct uECC_Curve_t* curve = uECC_secp256r1();

//     int ok = uECC_shared_secret(
//         rawXY,
//         antiSpoofingPrivateKey,
//         sharedSecretOut,
//         curve
//     );

//     if (!ok)
//     {
//         Serial.println("ECDH: shared secret computation failed");
//         return false;
//     }

//     *outLen = 32;
//     return true;
// }


// // ================================================================
// // SHA256 (Crypto library)
// // ================================================================

// void sha256_hash(const uint8_t* data, size_t len, uint8_t out[32])
// {
//     SHA256 sha;
//     sha.reset();
//     sha.update(data, len);
//     sha.finalize(out, 32);
// }


// // ================================================================
// // AES ECB (Crypto library, AES128)
// // ================================================================

// void aes_ecb_decrypt(const uint8_t key[16], const uint8_t in[16], uint8_t out[16])
// {
//     AES128 aes;
//     aes.setKey(key, 16);
//     aes.decryptBlock(out, in);
// }

// void aes_ecb_encrypt(const uint8_t key[16], const uint8_t in[16], uint8_t out[16])
// {
//     AES128 aes;
//     aes.setKey(key, 16);
//     aes.encryptBlock(out, in);
// }


// // ================================================================
// // BATTERY
// // ================================================================

// uint8_t getBatteryPercentage()
// {
//     digitalWrite(VBAT_ENABLE, LOW);   // divider circuit close karo
//     delayMicroseconds(200);

//     uint32_t currentSum = 0;
//     for (int i = 0; i < 15; i++)
//     {
//         currentSum += analogRead(PIN_VBAT);
//         delayMicroseconds(500);
//     }

//     uint16_t currentAverageSample = currentSum / 15;

//     adcSamplesHistory[historyIndex] = currentAverageSample;
//     historyIndex = (historyIndex + 1) % FILTER_SAMPLES;
//     if (historyIndex == 0) historyFull = true;

//     uint32_t totalHistorySum = 0;
//     int samplesCount = historyFull ? FILTER_SAMPLES : historyIndex;
//     if (samplesCount <= 0) samplesCount = 1;

//     for (int i = 0; i < samplesCount; i++)
//     {
//         totalHistorySum += adcSamplesHistory[i];
//     }

//     float rawValue = (float)totalHistorySum / samplesCount;

//     // nRF52840 ADC: analogReadResolution(12) set kiya hai setup() mein,
//     // isliye max 4095 hi rahega, jaisa ESP32 wale code mein tha.
//     // XIAO Sense ka onboard voltage divider ~ (1M / 510k) hai aur ADC
//     // reference 3.6V hota hai by default — neeche wala calibration
//     // factor apni multimeter reading se fine-tune kar lena.
//     // const float ADC_REF_VOLTAGE = 3.6f;
//     // const float DIVIDER_RATIO   = 1.403f; // XIAO Sense datasheet approx
//     // const float ADC_CALIBRATION = 1.0f;   // apni measured value se adjust karein



//     const float ADC_REF_VOLTAGE = 3.6f;
//     const float DIVIDER_RATIO   = 2.9608f; // (R16 + R17) / R17 = (1M + 510k) / 510k
//     const float ADC_CALIBRATION = 1.0f;   // apni measured value se adjust karein


//     float pinVoltage = ((rawValue * ADC_REF_VOLTAGE) / 4095.0f) * ADC_CALIBRATION;
//     float batteryVoltage = pinVoltage * DIVIDER_RATIO;

//     int percentage;

//     if (batteryVoltage >= 4.20f) percentage = 100;
//     else if (batteryVoltage >= 4.15f) percentage = 95 + (int)(((batteryVoltage - 4.15f) / 0.05f) * 5.0f);
//     else if (batteryVoltage >= 4.10f) percentage = 90 + (int)(((batteryVoltage - 4.10f) / 0.05f) * 5.0f);
//     else if (batteryVoltage >= 4.00f) percentage = 80 + (int)(((batteryVoltage - 4.00f) / 0.10f) * 10.0f);
//     else if (batteryVoltage >= 3.90f) percentage = 65 + (int)(((batteryVoltage - 3.90f) / 0.10f) * 15.0f);
//     else if (batteryVoltage >= 3.80f) percentage = 45 + (int)(((batteryVoltage - 3.80f) / 0.10f) * 20.0f);
//     else if (batteryVoltage >= 3.70f) percentage = 25 + (int)(((batteryVoltage - 3.70f) / 0.10f) * 20.0f);
//     else if (batteryVoltage >= 3.60f) percentage = 10 + (int)(((batteryVoltage - 3.60f) / 0.10f) * 15.0f);
//     else if (batteryVoltage >= 3.30f) percentage = (int)(((batteryVoltage - 3.30f) / 0.30f) * 10.0f);
//     else percentage = 0;

//     if (percentage > 100) percentage = 100;
//     if (percentage < 0) percentage = 0;

//     digitalWrite(VBAT_ENABLE, HIGH);  // divider band karke leakage current bachao

//     Serial.printf(
//         "[BATTERY] Raw ADC: %.1f | Battery: %.2fV | %d%%\n",
//         rawValue, batteryVoltage, percentage
//     );

//     return (uint8_t)percentage;
// }


// // ================================================================
// // BLE CONNECT / DISCONNECT CALLBACKS
// // ================================================================

// void connect_callback(uint16_t conn_handle)
// {
//     deviceConnected = true;
//     activeConnHandle = conn_handle;
//     connectTimestamp = millis();
//     mtuDebugPrinted = false;
//     Serial.println("Client Connected");

//     // APK khud MTU request nahi karta toh yahan se proactively maango,
//     // warna default 23-byte MTU par 180-byte audio notify() silently
//     // fail ho jaata hai.
//     BLEConnection* conn = Bluefruit.Connection(conn_handle);
//     if (conn != NULL)
//     {
//         conn->requestMtuExchange(247);
//         conn->requestDataLengthUpdate();
//         Serial.println("Requested MTU exchange (247) + data length update.");
//     }
// }

// void disconnect_callback(uint16_t conn_handle, uint8_t reason)
// {
//     deviceConnected = false;
//     activeConnHandle = BLE_CONN_HANDLE_INVALID;
//     Serial.println("Client Disconnected");
//     // Bluefruit.Advertising.restartOnDisconnect(true) already restarts
//     // advertising automatically — koi manual call ki zaroorat nahi.
// }


// // ================================================================
// // TEXT / APK CALLBACK
// // ================================================================

// void text_write_callback(uint16_t conn_hdl, BLECharacteristic* chr, uint8_t* data, uint16_t len)
// {
//     if (len == 0) return;

//     // nRF52 core ke WString.h mein String(const char*, length) overload
//     // nahi hai (ESP32 core mein hota hai), isliye pehle null-terminated
//     // buffer banao.
//     char buf[65];
//     size_t copyLen = (len < sizeof(buf) - 1) ? len : (sizeof(buf) - 1);
//     memcpy(buf, data, copyLen);
//     buf[copyLen] = '\0';

//     String value(buf);
//     value.trim();

//     Serial.print("BLE command received: [");
//     Serial.print(value);
//     Serial.println("]");

//     if (value.equalsIgnoreCase("SLEEP"))
//     {
//         Serial.println("SLEEP command received.");
//         if (!lowPowerMode)
//         {
//             lowPowerMode = true;
//             powerTransitionPending = true;
//             Serial.println("Entering low-power mode...");
//         }
//         return;
//     }

//     if (value.equalsIgnoreCase("WAKE"))
//     {
//         Serial.println("WAKE command received.");
//         if (lowPowerMode)
//         {
//             lowPowerMode = false;
//             wakeRequested = true;
//             Serial.println("Leaving low-power mode...");
//         }
//         return;
//     }

//     Serial.print("Transcription Update: ");
//     Serial.println(value.c_str());
// }


// // ================================================================
// // FAST PAIR - KEY BASED PAIRING
// // ================================================================

// void keybased_pairing_write_callback(uint16_t conn_hdl, BLECharacteristic* chr, uint8_t* data, uint16_t len)
// {
//     if (!fastPairKeyLoaded)
//     {
//         Serial.println("ERROR: Fast Pair key not loaded.");
//         return;
//     }

//     Serial.printf("KeyBasedPairing write received, %d bytes\n", len);

//     if (len < (16 + 65))
//     {
//         Serial.println("ERROR: Unexpected payload length.");
//         return;
//     }

//     const uint8_t* encryptedRequest = data;
//     const uint8_t* peerPublicKey = data + 16;
//     size_t peerPubLen = 65;

//     uint8_t sharedSecret[32];
//     size_t sharedLen = 0;

//     if (!derive_shared_secret(peerPublicKey, peerPubLen, sharedSecret, &sharedLen))
//     {
//         Serial.println("ERROR: ECDH failed.");
//         return;
//     }

//     uint8_t aesKey[32];
//     sha256_hash(sharedSecret, sharedLen, aesKey);

//     uint8_t decrypted[16];
//     aes_ecb_decrypt(aesKey, encryptedRequest, decrypted);

//     Serial.print("Decrypted request type byte: 0x");
//     Serial.println(decrypted[0], HEX);

//     uint8_t response[16] = {0};
//     response[0] = 0x01;

//     uint8_t encryptedResponse[16];
//     aes_ecb_encrypt(aesKey, response, encryptedResponse);

//     pKeyBasedPairingChar.notify(encryptedResponse, 16);

//     Serial.println("Key-based Pairing response sent.");
// }


// // ================================================================
// // FAST PAIR - PASSKEY
// // ================================================================

// void passkey_write_callback(uint16_t conn_hdl, BLECharacteristic* chr, uint8_t* data, uint16_t len)
// {
//     Serial.printf("Passkey characteristic write, %d bytes\n", len);
// }


// // ================================================================
// // FAST PAIR - ACCOUNT KEY
// // ================================================================

// void accountkey_write_callback(uint16_t conn_hdl, BLECharacteristic* chr, uint8_t* data, uint16_t len)
// {
//     if (len != 16)
//     {
//         Serial.println("ERROR: Unexpected Account Key length.");
//         return;
//     }

//     Serial.println("Account Key received, storing to InternalFS.");

//     InternalFS.begin();
//     File file(InternalFS);
//     file.open("/fp_account0.bin", FILE_O_WRITE);
//     file.write(data, 16);
//     file.close();
// }


// // ================================================================
// // PDM MIC SETUP (I2S ki jagah — onboard MP34DT05)
// // ================================================================

// // Staging buffer: PDM.available() har callback mein alag-alag amount
// // return karta hai (kabhi kam, kabhi zyada). Pehle hum jo bhi mila
// // wahi ek variable-length "chunk" bana kar BLE pe bhej dete the — iska
// // matlab har BLE packet mein audio ki duration alag-alag hoti thi.
// // Agar receiving app fixed-duration frames maan kar play karta hai, to
// // yehi cheez "kabhi fast kabhi slow" drift paida karti hai.
// //
// // Fix: samples ko yahan accumulate karo, aur sirf poore CHUNK_SIZE
// // (fixed 512 bytes = exactly 16ms @ 16kHz mono) ke frame hi queue
// // mein daalo. Bacha hua partial data agle callback ke liye rakha
// // jaata hai.
// static uint8_t pdmStagingBuffer[CHUNK_SIZE];
// static size_t  pdmStagingLen = 0;

// void onPDMdata()
// {
//     int bytesAvailable = PDM.available();
//     if (bytesAvailable <= 0) return;

//     if (bytesAvailable > (int)sizeof(pdmRawBuffer))
//     {
//         bytesAvailable = sizeof(pdmRawBuffer);
//     }

//     PDM.read(pdmRawBuffer, bytesAvailable);

//     if (lowPowerMode || !pdmRunning)
//     {
//         pdmStagingLen = 0;   // stale audio ko discard karo, mismatch na ho
//         return;
//     }

//     const uint8_t* src = (const uint8_t*)pdmRawBuffer;
//     size_t srcLen = (size_t)bytesAvailable;
//     size_t srcOffset = 0;

//     while (srcOffset < srcLen)
//     {
//         size_t spaceLeft = CHUNK_SIZE - pdmStagingLen;
//         size_t copyNow = (srcLen - srcOffset < spaceLeft)
//                          ? (srcLen - srcOffset)
//                          : spaceLeft;

//         memcpy(pdmStagingBuffer + pdmStagingLen, src + srcOffset, copyNow);
//         pdmStagingLen += copyNow;
//         srcOffset += copyNow;

//         if (pdmStagingLen == CHUNK_SIZE)
//         {
//             AudioChunk chunk;
//             chunk.len = CHUNK_SIZE;
//             chunk.captureUs = micros();   // asli mic timing yahin record hoti hai
//             memcpy(chunk.data, pdmStagingBuffer, CHUNK_SIZE);
//             pdmStagingLen = 0;

//             if (audioQueue != NULL)
//             {
//                 // PDM callback FreeRTOS task-context mein chalta hai
//                 // (ISR nahi), isliye normal xQueueSend safe hai.
//                 if (xQueueSend(audioQueue, &chunk, 0) != pdTRUE)
//                 {
//                     // Queue bhari hai — sabse purana chunk drop karke
//                     // is naye ko jagah do, taaki latency badhti na
//                     // jaaye (bacha hua backlog hi "fast catch-up" wala
//                     // symptom deta hai).
//                     AudioChunk discard;
//                     xQueueReceive(audioQueue, &discard, 0);
//                     xQueueSend(audioQueue, &chunk, 0);
//                 }
//             }
//         }
//     }
// }

// bool setup_pdm()
// {
//     Serial.println("Starting PDM mic...");

//     pdmStagingLen = 0;   // purana partial-frame data kabhi carry na ho

//     PDM.onReceive(onPDMdata);
//     PDM.setBufferSize(CHUNK_SIZE);

//     if (!PDM.begin(1, SAMPLE_RATE))   // mono, 16 kHz
//     {
//         Serial.println("PDM init failed!");
//         pdmRunning = false;
//         return false;
//     }

//     pdmRunning = true;
//     Serial.println("PDM mic started.");
//     return true;
// }

// void stop_pdm()
// {
//     if (!pdmRunning) return;

//     Serial.println("Stopping PDM mic for low power...");
//     PDM.end();
//     pdmRunning = false;
//     Serial.println("PDM mic stopped.");
// }


// // ================================================================
// // BLE SETUP
// // ================================================================

// void setup_ble()
// {
//     // IMPORTANT: nRF52/Bluefruit default ATT MTU is only 23 bytes
//     // (~20 bytes usable payload). ESP32 code used
//     // BLEDevice::setMTU(247) — yeh uska equivalent hai. Isko
//     // Bluefruit.begin() se PEHLE call karna zaroori hai.
//     // Adafruit ke apne streaming/high-throughput examples mein yeh call
//     // hamesha configPrphConn se PEHLE hoti hai — bina iske SoftDevice
//     // zyada bandwidth ke liye internal buffers reserve nahi karta, aur
//     // MTU 247 negotiate hone ke baad bhi actual throughput chhota rehta
//     // hai. Yeh maine pehle miss kar diya tha.
//     Bluefruit.configPrphBandwidth(BANDWIDTH_MAX);

//     Bluefruit.configPrphConn(
//         247,                                  // max MTU we'll support
//         BLE_GAP_EVENT_LENGTH_MIN,
//         20,                                   // bigger HVN notify queue (was: default ~5)
//         1                                     // max peripheral connections
//     );

//     // Audio streaming ke liye tight connection interval maangna zaroori
//     // hai — agar phone slow/default interval par settle ho jaaye
//     // (Android kabhi kabhi 30-50ms default use karta hai), to BLE radio
//     // ko itni baar airtime hi nahi milti ki 32KB/sec audio real-time
//     // mein nikal sake, aur queue peeche jama hoti jaati hai. Ye sirf
//     // hamari "preference" hai — phone final interval decide karta hai.
//     Bluefruit.Periph.setConnInterval(6, 12); // 7.5ms - 15ms

//     // NOTE: original ESP32 code kabhi connection interval ya PHY force
//     // nahi karta tha — sirf default negotiation par chalta tha. Yahan
//     // bhi wahi rakha hai; central (phone) jo bhi interval propose kare
//     // wahi accept karte hain, taaki koi renegotiation instability na ho.

//     Bluefruit.begin();
//     Bluefruit.setTxPower(4);
//     Bluefruit.setName("Aura Pendant");

//     Bluefruit.Periph.setConnectCallback(connect_callback);
//     Bluefruit.Periph.setDisconnectCallback(disconnect_callback);

//     // ------------------------------------------------------------
//     // CUSTOM SERVICE
//     // ------------------------------------------------------------

//     customService.begin();

//     pAudioCharacteristic.setProperties(CHR_PROPS_NOTIFY);
//     pAudioCharacteristic.setPermission(SECMODE_OPEN, SECMODE_NO_ACCESS);
//     pAudioCharacteristic.setMaxLen(AUDIO_CHUNK_PAYLOAD);
//     pAudioCharacteristic.begin();

//     pTextCharacteristic.setProperties(CHR_PROPS_WRITE);
//     pTextCharacteristic.setPermission(SECMODE_NO_ACCESS, SECMODE_OPEN);
//     pTextCharacteristic.setMaxLen(64);
//     pTextCharacteristic.setWriteCallback(text_write_callback);
//     pTextCharacteristic.begin();

//     // ------------------------------------------------------------
//     // BATTERY SERVICE (Adafruit built-in helper — 0x180F/0x2A19)
//     // ------------------------------------------------------------

//     blebas.begin();
//     blebas.write(getBatteryPercentage());

//     // ------------------------------------------------------------
//     // FAST PAIR SERVICE
//     // ------------------------------------------------------------

//     fastPairService.begin();

//     pModelIdChar.setProperties(CHR_PROPS_READ);
//     pModelIdChar.setPermission(SECMODE_OPEN, SECMODE_NO_ACCESS);
//     pModelIdChar.setFixedLen(3);
//     pModelIdChar.begin();
//     pModelIdChar.write(MODEL_ID, 3);

//     pKeyBasedPairingChar.setProperties(CHR_PROPS_WRITE | CHR_PROPS_NOTIFY);
//     pKeyBasedPairingChar.setPermission(SECMODE_OPEN, SECMODE_OPEN);
//     pKeyBasedPairingChar.setMaxLen(81);
//     pKeyBasedPairingChar.setWriteCallback(keybased_pairing_write_callback);
//     pKeyBasedPairingChar.begin();

//     pPasskeyChar.setProperties(CHR_PROPS_WRITE | CHR_PROPS_NOTIFY);
//     pPasskeyChar.setPermission(SECMODE_OPEN, SECMODE_OPEN);
//     pPasskeyChar.setMaxLen(16);
//     pPasskeyChar.setWriteCallback(passkey_write_callback);
//     pPasskeyChar.begin();

//     pAccountKeyChar.setProperties(CHR_PROPS_WRITE);
//     pAccountKeyChar.setPermission(SECMODE_NO_ACCESS, SECMODE_OPEN);
//     pAccountKeyChar.setMaxLen(16);
//     pAccountKeyChar.setWriteCallback(accountkey_write_callback);
//     pAccountKeyChar.begin();

//     // ------------------------------------------------------------
//     // ADVERTISING
//     // ------------------------------------------------------------

//     Bluefruit.Advertising.addFlags(BLE_GAP_ADV_FLAGS_LE_ONLY_GENERAL_DISC_MODE);

//     // Fast Pair service-data: type 0x16, UUID16 (LE) + Model ID (3 bytes)
//     uint8_t fpAdvData[6];
//     fpAdvData[0] = (uint8_t)(FASTPAIR_SERVICE_UUID_16 & 0xFF);
//     fpAdvData[1] = (uint8_t)(FASTPAIR_SERVICE_UUID_16 >> 8);
//     fpAdvData[2] = MODEL_ID[0];
//     fpAdvData[3] = MODEL_ID[1];
//     fpAdvData[4] = MODEL_ID[2];
//     Bluefruit.Advertising.addData(BLE_GAP_AD_TYPE_SERVICE_DATA, fpAdvData, 5);

//     Bluefruit.Advertising.addTxPower();
//     Bluefruit.Advertising.addService(customService);

//     // FIX: Device name "Aura Pendant" show nahi ho raha tha kyunki
//     // main advertising packet ki 31-byte limit already flags + Fast
//     // Pair service-data + TX power + custom 128-bit service UUID se
//     // hi bhar chuki thi — naam ke liye koi jagah bachi hi nahi thi,
//     // isliye woh silently drop ho jaata tha aur scanner "Unknown
//     // Device" dikhata tha. Scan response packet ka apna alag 31-byte
//     // budget hota hai, isliye naam wahan daal rahe hain.
//     Bluefruit.ScanResponse.addName();

//     Bluefruit.Advertising.restartOnDisconnect(true);
//     Bluefruit.Advertising.setInterval(32, 244);
//     Bluefruit.Advertising.setFastTimeout(30);
//     Bluefruit.Advertising.start(0);

//     Serial.println("Advertising and Services loaded successfully.");
// }


// // ================================================================
// // BLE SEND TASK (audio queue -> notify, same as original)
// // ================================================================

// // CHUNK_SIZE (512 bytes) = 256 samples @ 16kHz mono 16-bit = bilkul
// // 16ms ka audio. Ye chunk kitni bhi tezi se BLE radio bhej sakta ho,
// // use HAMESHA 16ms ke fasle par hi "release" karna hai — warna jab
// // radio free hota hai (fast) toh burst chala jaata hai aur jab busy
// // hota hai (slow) toh gap aa jaata hai, jo exactly "kabhi slow kabhi
// // fast" wala symptom deta hai. Yehi cheez ESP32 wale code mein
// // blocking I2S read + per-fragment delay naturally kar rahi thi.
// // Fallback duration agar kabhi timestamp available na ho (first chunk,
// // ya koi anomaly) — nominal 16kHz assumption, sirf as a safety default.
// #define CHUNK_DURATION_MS  (uint32_t)((CHUNK_SIZE / 2) * 1000UL / SAMPLE_RATE)

// // Kitna bhi ho jaaye, ek chunk ka gap itna kam ya itna zyada realistically
// // nahi ho sakta — agar timestamp se calculate kiya gap in bounds se bahar
// // nikle (jaise low-power wake ke turant baad, ya koi glitch), to hum
// // fallback duration use karte hain taaki koi ajeeb bahut lamba wait ya
// // zero-wait na ho jaaye.
// #define MIN_SANE_GAP_MS  8
// #define MAX_SANE_GAP_MS  40

// static uint32_t nextChunkDueMs = 0;
// static uint32_t lastCaptureUs = 0;
// static bool     haveLastCapture = false;

// void bleSendTask(void* pvParameters)
// {
//     AudioChunk chunk;

//     for (;;)
//     {
//         if (xQueueReceive(audioQueue, &chunk, pdMS_TO_TICKS(100)) == pdTRUE)
//         {
//             if (lowPowerMode) continue;
//             if (!deviceConnected) continue;

//             // --------------------------------------------------------
//             // REAL-TIME PACING: fixed 16ms maan lene ki jagah, mic ne
//             // asli mein is chunk aur pichle chunk ke beech kitna waqt
//             // liya tha (captureUs se), wahi gap yahan replay karo. Ye
//             // BLE/SoftDevice scheduling jitter ko bhi automatically
//             // absorb kar leta hai, kyunki hum "jaisa record hua waisa
//             // hi bhej rahe hain" — koi idealized assumption nahi.
//             // --------------------------------------------------------
//             uint32_t gapMs = CHUNK_DURATION_MS;   // safe default

//             if (haveLastCapture)
//             {
//                 uint32_t gapUs = chunk.captureUs - lastCaptureUs;  // wraparound-safe (unsigned)
//                 uint32_t candidateMs = gapUs / 1000UL;

//                 if (candidateMs >= MIN_SANE_GAP_MS && candidateMs <= MAX_SANE_GAP_MS)
//                 {
//                     gapMs = candidateMs;
//                 }
//                 // warna fallback (CHUNK_DURATION_MS) hi use hoga —
//                 // jaise low-power se wake hone ke baad ka pehla chunk.
//             }

//             lastCaptureUs = chunk.captureUs;
//             haveLastCapture = true;

//             uint32_t now = millis();

//             if (nextChunkDueMs == 0)
//             {
//                 nextChunkDueMs = now;   // pehla chunk turant bhejo
//             }

//             if (now < nextChunkDueMs)
//             {
//                 vTaskDelay(pdMS_TO_TICKS(nextChunkDueMs - now));
//             }
//             else if (now > nextChunkDueMs + 100)
//             {
//                 // Agar kisi wajah se (BLE disconnect glitch, PDM
//                 // restart, wgera) hum 100ms se zyada peeche reh gaye,
//                 // to purana schedule chhodo aur "abhi" se dobara shuru
//                 // karo — warna hum hamesha ke liye peeche hi rahenge
//                 // aur delay() calls jama hote jaate.
//                 nextChunkDueMs = now;
//             }

//             // --------------------------------------------------------
//             // FRAGMENTATION: is chunk ke andar fragments jitni jaldi
//             // ho sake bhejo (koi per-fragment delay nahi) — pacing
//             // sirf chunk-level par hai, fragment-level par nahi.
//             // --------------------------------------------------------
//             size_t maxPayload = AUDIO_CHUNK_PAYLOAD;

//             BLEConnection* conn = Bluefruit.Connection(activeConnHandle);
//             if (conn != NULL)
//             {
//                 uint16_t mtu = conn->getMtu();
//                 size_t usable = (mtu > 3) ? (size_t)(mtu - 3) : 20;
//                 if (usable < maxPayload) maxPayload = usable;
//             }
//             else
//             {
//                 maxPayload = 20;   // safe fallback = default un-negotiated MTU
//             }

//             size_t offset = 0;

//             while (offset < chunk.len)
//             {
//                 if (!deviceConnected || lowPowerMode) break;

//                 size_t currentLen =
//                     (chunk.len - offset < maxPayload)
//                     ? (chunk.len - offset)
//                     : maxPayload;

//                 bool sent = pAudioCharacteristic.notify(chunk.data + offset, currentLen);

//                 if (!sent)
//                 {
//                     // BLE stack ka internal HVN queue temporarily bhara
//                     // hai — backpressure hai, error nahi. Wahi fragment
//                     // dobara try karo, data kabhi drop mat karo.
//                     vTaskDelay(pdMS_TO_TICKS(2));
//                     continue;
//                 }

//                 offset += currentLen;
//             }

//             // Agla chunk uske ASLI recorded gap (gapMs) ke baad hi
//             // release hoga — chahe upar wala poora chunk 2ms mein
//             // nikal gaya ho ya 10ms mein. Ye fixed assumption ki
//             // jagah replay real capture timing use karta hai.
//             nextChunkDueMs += gapMs;
//         }
//     }
// }


// // ================================================================
// // TOUCH SLEEP / WAKE
// // ================================================================

// void configureTouchWakeup()
// {
//     pinMode(TOUCH_PIN, INPUT);
//     Serial.println("Touch pin configured (D1). SoftDevice auto-wakes on GPIO activity.");
// }

// void handleTouchControl()
// {
//     bool touched = (digitalRead(TOUCH_PIN) == TOUCH_ACTIVE);
//     unsigned long now = millis();

//     if (!touchWakeArmed)
//     {
//         if (!touched)
//         {
//             touchWakeArmed = true;
//             Serial.println("Touch released. Wake touch armed.");
//         }
//         return;
//     }

//     if (!touched) return;
//     if (now - lastTouchEvent < TOUCH_DEBOUNCE_MS) return;

//     lastTouchEvent = now;

//     if (!lowPowerMode)
//     {
//         Serial.println("TOUCH -> SLEEP");
//         lowPowerMode = true;
//         powerTransitionPending = true;
//         touchWakeArmed = false;
//     }
//     else
//     {
//         Serial.println("TOUCH -> WAKE");
//         lowPowerMode = false;
//         wakeRequested = true;
//         touchWakeArmed = false;
//     }
// }


// // ================================================================
// // LED BREATHING EFFECT
// // ================================================================

// void updateLedBreathing()
// {
//     if (lowPowerMode)
//     {
//         writeLed(0);
//         return;
//     }

//     unsigned long now = millis();
//     if (now - lastLedUpdate < LED_FADE_INTERVAL) return;
//     lastLedUpdate = now;

//     ledBrightness += ledFadeAmount;

//     if (ledBrightness >= 255)
//     {
//         ledBrightness = 255;
//         ledFadeAmount = -5;
//     }
//     else if (ledBrightness <= 0)
//     {
//         ledBrightness = 0;
//         ledFadeAmount = 5;
//     }

//     writeLed(ledBrightness);
// }


// // ================================================================
// // CHARGING STATUS LED BREATHING / SOLID (D3)
// // ================================================================

// void updateChargeLed()
// {
//     // nRF52840 ka hardware VBUS-detect register — batata hai ki
//     // charger/USB power abhi bhi physically connected hai ya nahi.
//     // CHG_STAT akela ye nahi bata sakta (Full-charge aur No-charger
//     // dono mein STAT = HIGH hi rehta hai), isliye VBUS check zaroori
//     // hai taaki charger nikalte hi LED turant OFF ho jaaye.
//     bool vbusPresent = (NRF_POWER->USBREGSTATUS & POWER_USBREGSTATUS_VBUSDETECT_Msk) != 0;

//     if (!vbusPresent)
//     {
//         // Charger nikla hua hai -> LED poori tarah OFF
//         chgLedBrightness = 0;
//         chgLedFadeAmount = 5;   // agli baar charging shuru ho to fade upar se hi start ho
//         writeChgLed(0);
//         return;
//     }

//     bool isCharging = (digitalRead(CHG_STAT_PIN) == LOW);   // Low = Charging

//     if (isCharging)
//     {
//         unsigned long now = millis();
//         if (now - lastChgLedUpdate < LED_FADE_INTERVAL) return;
//         lastChgLedUpdate = now;

//         chgLedBrightness += chgLedFadeAmount;

//         if (chgLedBrightness >= 255)
//         {
//             chgLedBrightness = 255;
//             chgLedFadeAmount = -5;
//         }
//         else if (chgLedBrightness <= 0)
//         {
//             chgLedBrightness = 0;
//             chgLedFadeAmount = 5;
//         }

//         writeChgLed(chgLedBrightness);
//     }
//     else
//     {
//         // VBUS hai lekin STAT = HIGH -> charging complete (Full) -> solid ON
//         chgLedBrightness = 255;
//         chgLedFadeAmount = -5;   // agli baar charging shuru ho to fade neeche se hi start ho
//         writeChgLed(255);
//     }
// }


// // ================================================================
// // ENTER / EXIT LOW POWER
// // ================================================================

// void enterLowPowerMode()
// {
//     Serial.println("================================");
//     Serial.println("ENTERING LOW POWER MODE");
//     Serial.println("================================");

//     if (bleSendTaskHandle != NULL) vTaskSuspend(bleSendTaskHandle);
//     if (audioQueue != NULL) xQueueReset(audioQueue);

//     stop_pdm();

//     writeLed(0);

//     Serial.println("PDM mic released.");
//     Serial.println("BLE remains active.");
//     Serial.println("SoftDevice automatic sleep will now take over.");

//     powerTransitionPending = false;
// }

// void exitLowPowerMode()
// {
//     Serial.println("================================");
//     Serial.println("EXITING LOW POWER MODE");
//     Serial.println("================================");

//     setup_pdm();

//     if (bleSendTaskHandle != NULL) vTaskResume(bleSendTaskHandle);

//     writeLed(0);
//     ledBrightness = 0;
//     ledFadeAmount = 5;

//     Serial.println("PDM mic restarted.");
//     Serial.println("Normal operation restored.");

//     wakeRequested = false;
// }


// // ================================================================
// // SETUP
// // ================================================================

// void setup()
// {
//     Serial.begin(115200);
//     delay(500);

//     Serial.println();
//     Serial.println("================================");
//     Serial.println("AURA PENDANT (XIAO nRF52840 Sense)");
//     Serial.println("BLE + PDM AUDIO + BATTERY");
//     Serial.println("APK LOW-POWER CONTROL");
//     Serial.println("================================");

//     // ------------------------------------------------------------
//     // LED
//     // ------------------------------------------------------------

//     pinMode(LED_PIN, OUTPUT);
//     writeLed(0);
//     ledBrightness = 0;
//     ledFadeAmount = 5;

//     // ------------------------------------------------------------
//     // CHARGING STATUS LED (D3)
//     // ------------------------------------------------------------

//     pinMode(CHG_LED_PIN, OUTPUT);
//     writeChgLed(0);

//     pinMode(CHG_STAT_PIN, INPUT);

//     pinMode(CHG_CTRL_PIN, OUTPUT);
//     digitalWrite(CHG_CTRL_PIN, HIGH);   // Fast Charge enable
//     Serial.println("Fast charging enabled (CHG_CTRL = HIGH).");

//     // ------------------------------------------------------------
//     // TOUCH
//     // ------------------------------------------------------------

//     configureTouchWakeup();
//     delay(1000);

//     // ------------------------------------------------------------
//     // ADC
//     // ------------------------------------------------------------

//     pinMode(VBAT_ENABLE, OUTPUT);
//     digitalWrite(VBAT_ENABLE, HIGH);   // start disabled
//     analogReadResolution(12);          // 0-4095, ESP32 code ke jaisa

//     // ------------------------------------------------------------
//     // RANDOM SEED (uECC RNG ke liye)
//     // ------------------------------------------------------------

//     randomSeed(analogRead(PIN_VBAT) ^ micros());
//     uECC_set_rng(&uecc_rng);

//     // ------------------------------------------------------------
//     // FAST PAIR KEY
//     // ------------------------------------------------------------

//     fastPairKeyLoaded = load_fastpair_key();

//     // ------------------------------------------------------------
//     // BATTERY FILTER INIT
//     // ------------------------------------------------------------

//     Serial.println("Initializing battery filter...");
//     for (int i = 0; i < FILTER_SAMPLES; i++)
//     {
//         getBatteryPercentage();
//         delay(10);
//     }

//     // ------------------------------------------------------------
//     // PDM MIC
//     // ------------------------------------------------------------

//     setup_pdm();

//     // ------------------------------------------------------------
//     // BLE
//     // ------------------------------------------------------------

//     setup_ble();

//     // ------------------------------------------------------------
//     // AUDIO QUEUE
//     // ------------------------------------------------------------

//     audioQueue = xQueueCreate(24, sizeof(AudioChunk));
//     if (audioQueue == NULL)
//     {
//         Serial.println("ERROR: Audio queue creation failed!");
//     }

//     // ------------------------------------------------------------
//     // BLE SEND TASK
//     // (PDM capture ka apna task nahi chahiye — onPDMdata() callback
//     //  hi seedha queue mein data daal deta hai)
//     // ------------------------------------------------------------

//     xTaskCreate(
//         bleSendTask,
//         "ble_send",
//         4096,
//         NULL,
//         1,
//         &bleSendTaskHandle
//     );

//     Serial.println();
//     Serial.println("================================");
//     Serial.println("LIVE STREAMING MODE READY");
//     Serial.println("APK / TOUCH POWER CONTROL:");
//     Serial.println("  SLEEP -> Low Power Mode");
//     Serial.println("  WAKE  -> Normal Mode");
//     Serial.println("  TOUCH -> Toggle Sleep/Wake");
//     Serial.println("================================");
// }


// // ================================================================
// // LOOP
// // ================================================================

// void loop()
// {
//     unsigned long currentMillis = millis();

//     handleTouchControl();
//     updateLedBreathing();
//     updateChargeLed();

//     // Connect hone ke turant baad (3 sec) MTU print kar do — battery
//     // cycle (10 sec) ka wait mat karo, taaki Serial Monitor mein
//     // turant dikh jaaye ki negotiation ho paayi ya nahi.
//     if (deviceConnected && !mtuDebugPrinted && (currentMillis - connectTimestamp > 3000))
//     {
//         BLEConnection* mtuConn = Bluefruit.Connection(activeConnHandle);
//         if (mtuConn != NULL)
//         {
//             Serial.println("================================");
//             Serial.printf("[DEBUG] Negotiated MTU after connect: %d bytes\n", mtuConn->getMtu());
//             Serial.println("================================");
//             mtuDebugPrinted = true;
//         }
//     }

//     if (lowPowerMode && powerTransitionPending)
//     {
//         enterLowPowerMode();
//     }

//     if (!lowPowerMode && wakeRequested)
//     {
//         exitLowPowerMode();
//     }

//     if (currentMillis - lastBatteryCheck >= BATTERY_INTERVAL)
//     {
//         lastBatteryCheck = currentMillis;

//         uint8_t batPercent = getBatteryPercentage();

//         if (deviceConnected)
//         {
//             blebas.write(batPercent);
//             blebas.notify(batPercent);
//             Serial.println("Battery level notified to client.");

//             BLEConnection* dbgConn = Bluefruit.Connection(activeConnHandle);
//             if (dbgConn != NULL)
//             {
//                 Serial.printf("[DEBUG] Current negotiated MTU: %d bytes\n", dbgConn->getMtu());
//             }
//         }
//     }

//     if (lowPowerMode)
//     {
//         // Manual light-sleep call ki zaroorat nahi — SoftDevice khud
//         // idle time mein CPU ko sleep karwa deta hai jab BLE stack
//         // ready hota hai. Hum sirf loop ko relax karte hain.
//         delay(100);
//         return;
//     }

//     delay(10);
// }























// #include <Arduino.h>
// #include <bluefruit.h>
// #include <PDM.h>

// #include <Adafruit_LittleFS.h>
// #include <InternalFileSystem.h>
// using namespace Adafruit_LittleFS_Namespace;

// #include <Crypto.h>
// #include <SHA256.h>
// #include <AES.h>
// #include <uECC.h>


// // ================================================================
// // CUSTOM BLE SERVICE (audio + text) — same UUIDs as original
// // ================================================================

// #define SERVICE_UUID   "12345678-1234-1234-1234-123456789abc"
// #define AUDIO_UUID     "12345678-1234-1234-1234-123456789abd"
// #define TEXT_UUID      "12345678-1234-1234-1234-123456789abe"

// BLEService        customService(SERVICE_UUID);
// BLECharacteristic pAudioCharacteristic(AUDIO_UUID);
// BLECharacteristic pTextCharacteristic(TEXT_UUID);

// volatile bool deviceConnected = false;
// volatile uint16_t activeConnHandle = BLE_CONN_HANDLE_INVALID;
// volatile unsigned long connectTimestamp = 0;
// volatile bool mtuDebugPrinted = false;


// // ================================================================
// // AUDIO
// // ================================================================

// #define AUDIO_CHUNK_PAYLOAD 90


// // ================================================================
// // BATTERY SERVICE (Adafruit's built-in Battery Service helper)
// // ================================================================

// BLEBas blebas;

// // XIAO nRF52840 (Sense) onboard battery-read pin + enable pin.
// // VBAT_ENABLE must be pulled LOW to close the resistor-divider
// // read circuit before analogRead(PIN_VBAT).
// #ifndef PIN_VBAT
// #define PIN_VBAT P0_31
// #endif
// #ifndef VBAT_ENABLE
// #define VBAT_ENABLE P0_14  // some cores name this P0_14 / VBAT_ENABLE
// #endif

// unsigned long lastBatteryCheck = 0;
// const unsigned long BATTERY_INTERVAL = 10000;


// // ================================================================
// // BATTERY FILTER
// // ================================================================

// #define FILTER_SAMPLES 30
// uint16_t adcSamplesHistory[FILTER_SAMPLES] = {0};
// int historyIndex = 0;
// bool historyFull = false;


// // ================================================================
// // GOOGLE FAST PAIR
// // ================================================================

// #define FASTPAIR_SERVICE_UUID_16   0xFE2C

// #define MODEL_ID_CHAR_UUID \
//         "FE2C1233-8366-4814-8EB0-01DE32100BEA"

// #define KEYBASED_PAIRING_CHAR_UUID \
//         "FE2C1234-8366-4814-8EB0-01DE32100BEA"

// #define PASSKEY_CHAR_UUID \
//         "FE2C1235-8366-4814-8EB0-01DE32100BEA"

// #define ACCOUNTKEY_CHAR_UUID \
//         "FE2C1236-8366-4814-8EB0-01DE32100BEA"

// const uint8_t MODEL_ID[3] = { 0x23, 0xD0, 0xBB };

// BLEService        fastPairService(FASTPAIR_SERVICE_UUID_16);
// BLECharacteristic pModelIdChar(MODEL_ID_CHAR_UUID);
// BLECharacteristic pKeyBasedPairingChar(KEYBASED_PAIRING_CHAR_UUID);
// BLECharacteristic pPasskeyChar(PASSKEY_CHAR_UUID);
// BLECharacteristic pAccountKeyChar(ACCOUNTKEY_CHAR_UUID);

// #define ANTISPOOF_PRIVKEY_LEN 32
// uint8_t antiSpoofingPrivateKey[ANTISPOOF_PRIVKEY_LEN];
// bool fastPairKeyLoaded = false;


// // ================================================================
// // PDM MICROPHONE (onboard MP34DT05, INMP441 ki jagah)
// // ================================================================

// #define SAMPLE_RATE   16000
// #define CHUNK_SIZE    512     // bytes (256 x int16 samples)

// struct AudioChunk
// {
//     uint8_t data[CHUNK_SIZE];
//     size_t len;
//     uint32_t captureUs;   // micros() jab ye chunk poora hua tha (real mic timing)
// };

// QueueHandle_t audioQueue = NULL;
// TaskHandle_t  bleSendTaskHandle = NULL;

// static int16_t pdmRawBuffer[CHUNK_SIZE / 2];
// volatile bool pdmRunning = false;


// // ================================================================
// // POWER MANAGEMENT
// // ================================================================

// volatile bool lowPowerMode = false;
// volatile bool powerTransitionPending = false;
// volatile bool wakeRequested = false;

// // NOTE: nRF52840 ke saath jab BLE SoftDevice active hota hai, CPU
// // automatically har idle moment par sleep (WFE) mein chala jaata hai —
// // ESP32 ke esp_pm_configure()/light-sleep jaisa manual config karne ki
// // zaroorat nahi. Hum sirf audio/PDM peripheral ko on/off karke power
// // bachate hain, jaisa neeche enterLowPowerMode()/exitLowPowerMode() mein
// // hai.


// // ================================================================
// // TOUCH CONTROL
// // ================================================================

// #define TOUCH_PIN D1        // TTP223 OUT -> XIAO D1 se connect karein
// #define TOUCH_ACTIVE HIGH

// volatile bool touchWakeArmed = true;
// unsigned long lastTouchEvent = 0;
// const unsigned long TOUCH_DEBOUNCE_MS = 300;


// // ================================================================
// // LED
// // ================================================================

// // XIAO nRF52840 Sense ka onboard LED (LED_BUILTIN) active-LOW hota hai.
// #define LED_PIN D2
// #define LED_ACTIVE_LOW false


// int ledBrightness = -10;
// int ledFadeAmount = 5;
// unsigned long lastLedUpdate = 0;
// const unsigned long LED_FADE_INTERVAL = 100;

// void writeLed(int brightness)
// {
//     int duty = LED_ACTIVE_LOW ? (255 - brightness) : brightness;
//     analogWrite(LED_PIN, duty);
// }


// // ================================================================
// // CHARGING STATUS LED (D3)
// // ================================================================
// #define CHG_LED_PIN   D3
// #define CHG_STAT_PIN  NRF_GPIO_PIN_MAP(0, 17)   // BQ25101 STAT: LOW = Charging, HIGH = Full/Idle
// #define CHG_CTRL_PIN  NRF_GPIO_PIN_MAP(0, 13)   // BQ25101 CHG_CTRL: HIGH = Fast Charge, LOW = Std Charge

// int chgLedBrightness = 0;
// int chgLedFadeAmount = 5;
// unsigned long lastChgLedUpdate = 0;

// void writeChgLed(int brightness)
// {
//     analogWrite(CHG_LED_PIN, brightness);
// }


// // ================================================================
// // FAST PAIR KEY STORAGE (InternalFS ki jagah ESP32 ke Preferences ki)
// // ================================================================

// void provision_fastpair_key(const uint8_t* key, size_t len)
// {
//     InternalFS.begin();

//     File file(InternalFS);
//     file.open("/fp_priv.bin", FILE_O_WRITE);
//     file.write(key, len);
//     file.close();

//     Serial.println("Fast Pair private key stored in InternalFS.");
// }

// bool load_fastpair_key()
// {
//     InternalFS.begin();

//     File file(InternalFS);
//     if (!file.open("/fp_priv.bin", FILE_O_READ))
//     {
//         Serial.println("WARNING: Fast Pair key not provisioned yet.");
//         return false;
//     }

//     int32_t n = file.read(antiSpoofingPrivateKey, ANTISPOOF_PRIVKEY_LEN);
//     file.close();

//     if (n != ANTISPOOF_PRIVKEY_LEN)
//     {
//         Serial.println("WARNING: Fast Pair key length mismatch.");
//         return false;
//     }

//     return true;
// }


// // ================================================================
// // CRYPTO - ECDH (micro-ecc, secp256r1) — mbedtls ecdh ki jagah
// // ================================================================

// static int uecc_rng(uint8_t* dest, unsigned size)
// {
//     for (unsigned i = 0; i < size; i++)
//     {
//         dest[i] = (uint8_t)random(0, 256);
//     }
//     return 1;
// }

// bool derive_shared_secret(
//     const uint8_t* peerPublicKey65,  // 0x04 || X(32) || Y(32) format
//     size_t peerPubLen,
//     uint8_t* sharedSecretOut,        // 32 bytes out
//     size_t* outLen
// )
// {
//     if (peerPubLen != 65 || peerPublicKey65[0] != 0x04)
//     {
//         Serial.println("ECDH: unexpected public key format");
//         return false;
//     }

//     // micro-ecc wants raw X||Y (64 bytes), no 0x04 prefix.
//     const uint8_t* rawXY = peerPublicKey65 + 1;

//     const struct uECC_Curve_t* curve = uECC_secp256r1();

//     int ok = uECC_shared_secret(
//         rawXY,
//         antiSpoofingPrivateKey,
//         sharedSecretOut,
//         curve
//     );

//     if (!ok)
//     {
//         Serial.println("ECDH: shared secret computation failed");
//         return false;
//     }

//     *outLen = 32;
//     return true;
// }


// // ================================================================
// // SHA256 (Crypto library)
// // ================================================================

// void sha256_hash(const uint8_t* data, size_t len, uint8_t out[32])
// {
//     SHA256 sha;
//     sha.reset();
//     sha.update(data, len);
//     sha.finalize(out, 32);
// }


// // ================================================================
// // AES ECB (Crypto library, AES128)
// // ================================================================

// void aes_ecb_decrypt(const uint8_t key[16], const uint8_t in[16], uint8_t out[16])
// {
//     AES128 aes;
//     aes.setKey(key, 16);
//     aes.decryptBlock(out, in);
// }

// void aes_ecb_encrypt(const uint8_t key[16], const uint8_t in[16], uint8_t out[16])
// {
//     AES128 aes;
//     aes.setKey(key, 16);
//     aes.encryptBlock(out, in);
// }


// // ================================================================
// // BATTERY
// // ================================================================

// uint8_t getBatteryPercentage()
// {
//     digitalWrite(VBAT_ENABLE, LOW);   // divider circuit close karo
//     delayMicroseconds(200);

//     uint32_t currentSum = 0;
//     for (int i = 0; i < 15; i++)
//     {
//         currentSum += analogRead(PIN_VBAT);
//         delayMicroseconds(500);
//     }

//     uint16_t currentAverageSample = currentSum / 15;

//     adcSamplesHistory[historyIndex] = currentAverageSample;
//     historyIndex = (historyIndex + 1) % FILTER_SAMPLES;
//     if (historyIndex == 0) historyFull = true;

//     uint32_t totalHistorySum = 0;
//     int samplesCount = historyFull ? FILTER_SAMPLES : historyIndex;
//     if (samplesCount <= 0) samplesCount = 1;

//     for (int i = 0; i < samplesCount; i++)
//     {
//         totalHistorySum += adcSamplesHistory[i];
//     }

//     float rawValue = (float)totalHistorySum / samplesCount;

//     // nRF52840 ADC: analogReadResolution(12) set kiya hai setup() mein,
//     // isliye max 4095 hi rahega, jaisa ESP32 wale code mein tha.
//     // XIAO Sense ka onboard voltage divider ~ (1M / 510k) hai aur ADC
//     // reference 3.6V hota hai by default — neeche wala calibration
//     // factor apni multimeter reading se fine-tune kar lena.
//     // const float ADC_REF_VOLTAGE = 3.6f;
//     // const float DIVIDER_RATIO   = 1.403f; // XIAO Sense datasheet approx
//     // const float ADC_CALIBRATION = 1.0f;   // apni measured value se adjust karein



//     const float ADC_REF_VOLTAGE = 3.6f;
//     const float DIVIDER_RATIO   = 2.9608f; // (R16 + R17) / R17 = (1M + 510k) / 510k
//     const float ADC_CALIBRATION = 1.0f;   // apni measured value se adjust karein


//     float pinVoltage = ((rawValue * ADC_REF_VOLTAGE) / 4095.0f) * ADC_CALIBRATION;
//     float batteryVoltage = pinVoltage * DIVIDER_RATIO;

//     int percentage;

//     if (batteryVoltage >= 4.20f) percentage = 100;
//     else if (batteryVoltage >= 4.15f) percentage = 95 + (int)(((batteryVoltage - 4.15f) / 0.05f) * 5.0f);
//     else if (batteryVoltage >= 4.10f) percentage = 90 + (int)(((batteryVoltage - 4.10f) / 0.05f) * 5.0f);
//     else if (batteryVoltage >= 4.00f) percentage = 80 + (int)(((batteryVoltage - 4.00f) / 0.10f) * 10.0f);
//     else if (batteryVoltage >= 3.90f) percentage = 65 + (int)(((batteryVoltage - 3.90f) / 0.10f) * 15.0f);
//     else if (batteryVoltage >= 3.80f) percentage = 45 + (int)(((batteryVoltage - 3.80f) / 0.10f) * 20.0f);
//     else if (batteryVoltage >= 3.70f) percentage = 25 + (int)(((batteryVoltage - 3.70f) / 0.10f) * 20.0f);
//     else if (batteryVoltage >= 3.60f) percentage = 10 + (int)(((batteryVoltage - 3.60f) / 0.10f) * 15.0f);
//     else if (batteryVoltage >= 3.30f) percentage = (int)(((batteryVoltage - 3.30f) / 0.30f) * 10.0f);
//     else percentage = 0;

//     if (percentage > 100) percentage = 100;
//     if (percentage < 0) percentage = 0;

//     digitalWrite(VBAT_ENABLE, HIGH);  // divider band karke leakage current bachao

//     Serial.printf(
//         "[BATTERY] Raw ADC: %.1f | Battery: %.2fV | %d%%\n",
//         rawValue, batteryVoltage, percentage
//     );

//     return (uint8_t)percentage;
// }


// // ================================================================
// // BLE CONNECT / DISCONNECT CALLBACKS
// // ================================================================

// void connect_callback(uint16_t conn_handle)
// {
//     deviceConnected = true;
//     activeConnHandle = conn_handle;
//     connectTimestamp = millis();
//     mtuDebugPrinted = false;
//     Serial.println("Client Connected");

//     // APK khud MTU request nahi karta toh yahan se proactively maango,
//     // warna default 23-byte MTU par 180-byte audio notify() silently
//     // fail ho jaata hai.
//     BLEConnection* conn = Bluefruit.Connection(conn_handle);
//     if (conn != NULL)
//     {
//         conn->requestMtuExchange(247);
//         conn->requestDataLengthUpdate();
//         Serial.println("Requested MTU exchange (247) + data length update.");
//     }
// }

// void disconnect_callback(uint16_t conn_handle, uint8_t reason)
// {
//     deviceConnected = false;
//     activeConnHandle = BLE_CONN_HANDLE_INVALID;
//     Serial.println("Client Disconnected");
//     // Bluefruit.Advertising.restartOnDisconnect(true) already restarts
//     // advertising automatically — koi manual call ki zaroorat nahi.
// }


// // ================================================================
// // TEXT / APK CALLBACK
// // ================================================================

// void text_write_callback(uint16_t conn_hdl, BLECharacteristic* chr, uint8_t* data, uint16_t len)
// {
//     if (len == 0) return;

//     // nRF52 core ke WString.h mein String(const char*, length) overload
//     // nahi hai (ESP32 core mein hota hai), isliye pehle null-terminated
//     // buffer banao.
//     char buf[65];
//     size_t copyLen = (len < sizeof(buf) - 1) ? len : (sizeof(buf) - 1);
//     memcpy(buf, data, copyLen);
//     buf[copyLen] = '\0';

//     String value(buf);
//     value.trim();

//     Serial.print("BLE command received: [");
//     Serial.print(value);
//     Serial.println("]");

//     if (value.equalsIgnoreCase("SLEEP"))
//     {
//         Serial.println("SLEEP command received.");
//         if (!lowPowerMode)
//         {
//             lowPowerMode = true;
//             powerTransitionPending = true;
//             Serial.println("Entering low-power mode...");
//         }
//         return;
//     }

//     if (value.equalsIgnoreCase("WAKE"))
//     {
//         Serial.println("WAKE command received.");
//         if (lowPowerMode)
//         {
//             lowPowerMode = false;
//             wakeRequested = true;
//             Serial.println("Leaving low-power mode...");
//         }
//         return;
//     }

//     Serial.print("Transcription Update: ");
//     Serial.println(value.c_str());
// }


// // ================================================================
// // FAST PAIR - KEY BASED PAIRING
// // ================================================================

// void keybased_pairing_write_callback(uint16_t conn_hdl, BLECharacteristic* chr, uint8_t* data, uint16_t len)
// {
//     if (!fastPairKeyLoaded)
//     {
//         Serial.println("ERROR: Fast Pair key not loaded.");
//         return;
//     }

//     Serial.printf("KeyBasedPairing write received, %d bytes\n", len);

//     if (len < (16 + 65))
//     {
//         Serial.println("ERROR: Unexpected payload length.");
//         return;
//     }

//     const uint8_t* encryptedRequest = data;
//     const uint8_t* peerPublicKey = data + 16;
//     size_t peerPubLen = 65;

//     uint8_t sharedSecret[32];
//     size_t sharedLen = 0;

//     if (!derive_shared_secret(peerPublicKey, peerPubLen, sharedSecret, &sharedLen))
//     {
//         Serial.println("ERROR: ECDH failed.");
//         return;
//     }

//     uint8_t aesKey[32];
//     sha256_hash(sharedSecret, sharedLen, aesKey);

//     uint8_t decrypted[16];
//     aes_ecb_decrypt(aesKey, encryptedRequest, decrypted);

//     Serial.print("Decrypted request type byte: 0x");
//     Serial.println(decrypted[0], HEX);

//     uint8_t response[16] = {0};
//     response[0] = 0x01;

//     uint8_t encryptedResponse[16];
//     aes_ecb_encrypt(aesKey, response, encryptedResponse);

//     pKeyBasedPairingChar.notify(encryptedResponse, 16);

//     Serial.println("Key-based Pairing response sent.");
// }


// // ================================================================
// // FAST PAIR - PASSKEY
// // ================================================================

// void passkey_write_callback(uint16_t conn_hdl, BLECharacteristic* chr, uint8_t* data, uint16_t len)
// {
//     Serial.printf("Passkey characteristic write, %d bytes\n", len);
// }


// // ================================================================
// // FAST PAIR - ACCOUNT KEY
// // ================================================================

// void accountkey_write_callback(uint16_t conn_hdl, BLECharacteristic* chr, uint8_t* data, uint16_t len)
// {
//     if (len != 16)
//     {
//         Serial.println("ERROR: Unexpected Account Key length.");
//         return;
//     }

//     Serial.println("Account Key received, storing to InternalFS.");

//     InternalFS.begin();
//     File file(InternalFS);
//     file.open("/fp_account0.bin", FILE_O_WRITE);
//     file.write(data, 16);
//     file.close();
// }


// // ================================================================
// // PDM MIC SETUP (I2S ki jagah — onboard MP34DT05)
// // ================================================================

// // Staging buffer: PDM.available() har callback mein alag-alag amount
// // return karta hai (kabhi kam, kabhi zyada). Pehle hum jo bhi mila
// // wahi ek variable-length "chunk" bana kar BLE pe bhej dete the — iska
// // matlab har BLE packet mein audio ki duration alag-alag hoti thi.
// // Agar receiving app fixed-duration frames maan kar play karta hai, to
// // yehi cheez "kabhi fast kabhi slow" drift paida karti hai.
// //
// // Fix: samples ko yahan accumulate karo, aur sirf poore CHUNK_SIZE
// // (fixed 512 bytes = exactly 16ms @ 16kHz mono) ke frame hi queue
// // mein daalo. Bacha hua partial data agle callback ke liye rakha
// // jaata hai.
// static uint8_t pdmStagingBuffer[CHUNK_SIZE];
// static size_t  pdmStagingLen = 0;

// void onPDMdata()
// {
//     int bytesAvailable = PDM.available();
//     if (bytesAvailable <= 0) return;

//     if (bytesAvailable > (int)sizeof(pdmRawBuffer))
//     {
//         bytesAvailable = sizeof(pdmRawBuffer);
//     }

//     PDM.read(pdmRawBuffer, bytesAvailable);

//     if (lowPowerMode || !pdmRunning)
//     {
//         pdmStagingLen = 0;   // stale audio ko discard karo, mismatch na ho
//         return;
//     }

//     const uint8_t* src = (const uint8_t*)pdmRawBuffer;
//     size_t srcLen = (size_t)bytesAvailable;
//     size_t srcOffset = 0;

//     while (srcOffset < srcLen)
//     {
//         size_t spaceLeft = CHUNK_SIZE - pdmStagingLen;
//         size_t copyNow = (srcLen - srcOffset < spaceLeft)
//                          ? (srcLen - srcOffset)
//                          : spaceLeft;

//         memcpy(pdmStagingBuffer + pdmStagingLen, src + srcOffset, copyNow);
//         pdmStagingLen += copyNow;
//         srcOffset += copyNow;

//         if (pdmStagingLen == CHUNK_SIZE)
//         {
//             AudioChunk chunk;
//             chunk.len = CHUNK_SIZE;
//             chunk.captureUs = micros();   // asli mic timing yahin record hoti hai
//             memcpy(chunk.data, pdmStagingBuffer, CHUNK_SIZE);
//             pdmStagingLen = 0;

//             if (audioQueue != NULL)
//             {
//                 // PDM callback FreeRTOS task-context mein chalta hai
//                 // (ISR nahi), isliye normal xQueueSend safe hai.
//                 if (xQueueSend(audioQueue, &chunk, 0) != pdTRUE)
//                 {
//                     // Queue bhari hai — sabse purana chunk drop karke
//                     // is naye ko jagah do, taaki latency badhti na
//                     // jaaye (bacha hua backlog hi "fast catch-up" wala
//                     // symptom deta hai).
//                     AudioChunk discard;
//                     xQueueReceive(audioQueue, &discard, 0);
//                     xQueueSend(audioQueue, &chunk, 0);
//                 }
//             }
//         }
//     }
// }

// bool setup_pdm()
// {
//     Serial.println("Starting PDM mic...");

//     pdmStagingLen = 0;   // purana partial-frame data kabhi carry na ho

//     PDM.onReceive(onPDMdata);
//     PDM.setBufferSize(CHUNK_SIZE);

//     if (!PDM.begin(1, SAMPLE_RATE))   // mono, 16 kHz
//     {
//         Serial.println("PDM init failed!");
//         pdmRunning = false;
//         return false;
//     }

//     pdmRunning = true;
//     Serial.println("PDM mic started.");
//     return true;
// }

// void stop_pdm()
// {
//     if (!pdmRunning) return;

//     Serial.println("Stopping PDM mic for low power...");
//     PDM.end();
//     pdmRunning = false;
//     Serial.println("PDM mic stopped.");
// }


// // ================================================================
// // BLE SETUP
// // ================================================================

// void setup_ble()
// {
//     // IMPORTANT: nRF52/Bluefruit default ATT MTU is only 23 bytes
//     // (~20 bytes usable payload). ESP32 code used
//     // BLEDevice::setMTU(247) — yeh uska equivalent hai. Isko
//     // Bluefruit.begin() se PEHLE call karna zaroori hai.
//     // Adafruit ke apne streaming/high-throughput examples mein yeh call
//     // hamesha configPrphConn se PEHLE hoti hai — bina iske SoftDevice
//     // zyada bandwidth ke liye internal buffers reserve nahi karta, aur
//     // MTU 247 negotiate hone ke baad bhi actual throughput chhota rehta
//     // hai. Yeh maine pehle miss kar diya tha.
//     Bluefruit.configPrphBandwidth(BANDWIDTH_MAX);

//     Bluefruit.configPrphConn(
//         247,                                  // max MTU we'll support
//         BLE_GAP_EVENT_LENGTH_MIN,
//         20,                                   // bigger HVN notify queue (was: default ~5)
//         1                                     // max peripheral connections
//     );

//     // Audio streaming ke liye tight connection interval maangna zaroori
//     // hai — agar phone slow/default interval par settle ho jaaye
//     // (Android kabhi kabhi 30-50ms default use karta hai), to BLE radio
//     // ko itni baar airtime hi nahi milti ki 32KB/sec audio real-time
//     // mein nikal sake, aur queue peeche jama hoti jaati hai. Ye sirf
//     // hamari "preference" hai — phone final interval decide karta hai.
//     Bluefruit.Periph.setConnInterval(6, 12); // 7.5ms - 15ms

//     // NOTE: original ESP32 code kabhi connection interval ya PHY force
//     // nahi karta tha — sirf default negotiation par chalta tha. Yahan
//     // bhi wahi rakha hai; central (phone) jo bhi interval propose kare
//     // wahi accept karte hain, taaki koi renegotiation instability na ho.

//     Bluefruit.begin();
//     Bluefruit.autoConnLed(false);   // onboard blue LED ka auto blink/connect indicator band karo
//     Bluefruit.setTxPower(4);
//     Bluefruit.setName("Aura Pendant");

//     Bluefruit.Periph.setConnectCallback(connect_callback);
//     Bluefruit.Periph.setDisconnectCallback(disconnect_callback);

//     // ------------------------------------------------------------
//     // CUSTOM SERVICE
//     // ------------------------------------------------------------

//     customService.begin();

//     pAudioCharacteristic.setProperties(CHR_PROPS_NOTIFY);
//     pAudioCharacteristic.setPermission(SECMODE_OPEN, SECMODE_NO_ACCESS);
//     pAudioCharacteristic.setMaxLen(AUDIO_CHUNK_PAYLOAD);
//     pAudioCharacteristic.begin();

//     pTextCharacteristic.setProperties(CHR_PROPS_WRITE);
//     pTextCharacteristic.setPermission(SECMODE_NO_ACCESS, SECMODE_OPEN);
//     pTextCharacteristic.setMaxLen(64);
//     pTextCharacteristic.setWriteCallback(text_write_callback);
//     pTextCharacteristic.begin();

//     // ------------------------------------------------------------
//     // BATTERY SERVICE (Adafruit built-in helper — 0x180F/0x2A19)
//     // ------------------------------------------------------------

//     blebas.begin();
//     blebas.write(getBatteryPercentage());

//     // ------------------------------------------------------------
//     // FAST PAIR SERVICE
//     // ------------------------------------------------------------

//     fastPairService.begin();

//     pModelIdChar.setProperties(CHR_PROPS_READ);
//     pModelIdChar.setPermission(SECMODE_OPEN, SECMODE_NO_ACCESS);
//     pModelIdChar.setFixedLen(3);
//     pModelIdChar.begin();
//     pModelIdChar.write(MODEL_ID, 3);

//     pKeyBasedPairingChar.setProperties(CHR_PROPS_WRITE | CHR_PROPS_NOTIFY);
//     pKeyBasedPairingChar.setPermission(SECMODE_OPEN, SECMODE_OPEN);
//     pKeyBasedPairingChar.setMaxLen(81);
//     pKeyBasedPairingChar.setWriteCallback(keybased_pairing_write_callback);
//     pKeyBasedPairingChar.begin();

//     pPasskeyChar.setProperties(CHR_PROPS_WRITE | CHR_PROPS_NOTIFY);
//     pPasskeyChar.setPermission(SECMODE_OPEN, SECMODE_OPEN);
//     pPasskeyChar.setMaxLen(16);
//     pPasskeyChar.setWriteCallback(passkey_write_callback);
//     pPasskeyChar.begin();

//     pAccountKeyChar.setProperties(CHR_PROPS_WRITE);
//     pAccountKeyChar.setPermission(SECMODE_NO_ACCESS, SECMODE_OPEN);
//     pAccountKeyChar.setMaxLen(16);
//     pAccountKeyChar.setWriteCallback(accountkey_write_callback);
//     pAccountKeyChar.begin();

//     // ------------------------------------------------------------
//     // ADVERTISING
//     // ------------------------------------------------------------

//     Bluefruit.Advertising.addFlags(BLE_GAP_ADV_FLAGS_LE_ONLY_GENERAL_DISC_MODE);

//     // Fast Pair service-data: type 0x16, UUID16 (LE) + Model ID (3 bytes)
//     uint8_t fpAdvData[6];
//     fpAdvData[0] = (uint8_t)(FASTPAIR_SERVICE_UUID_16 & 0xFF);
//     fpAdvData[1] = (uint8_t)(FASTPAIR_SERVICE_UUID_16 >> 8);
//     fpAdvData[2] = MODEL_ID[0];
//     fpAdvData[3] = MODEL_ID[1];
//     fpAdvData[4] = MODEL_ID[2];
//     Bluefruit.Advertising.addData(BLE_GAP_AD_TYPE_SERVICE_DATA, fpAdvData, 5);

//     Bluefruit.Advertising.addTxPower();
//     Bluefruit.Advertising.addService(customService);

//     // FIX: Device name "Aura Pendant" show nahi ho raha tha kyunki
//     // main advertising packet ki 31-byte limit already flags + Fast
//     // Pair service-data + TX power + custom 128-bit service UUID se
//     // hi bhar chuki thi — naam ke liye koi jagah bachi hi nahi thi,
//     // isliye woh silently drop ho jaata tha aur scanner "Unknown
//     // Device" dikhata tha. Scan response packet ka apna alag 31-byte
//     // budget hota hai, isliye naam wahan daal rahe hain.
//     Bluefruit.ScanResponse.addName();

//     Bluefruit.Advertising.restartOnDisconnect(true);
//     Bluefruit.Advertising.setInterval(32, 244);
//     Bluefruit.Advertising.setFastTimeout(30);
//     Bluefruit.Advertising.start(0);

//     Serial.println("Advertising and Services loaded successfully.");
// }


// // ================================================================
// // BLE SEND TASK (audio queue -> notify, same as original)
// // ================================================================

// // CHUNK_SIZE (512 bytes) = 256 samples @ 16kHz mono 16-bit = bilkul
// // 16ms ka audio. Ye chunk kitni bhi tezi se BLE radio bhej sakta ho,
// // use HAMESHA 16ms ke fasle par hi "release" karna hai — warna jab
// // radio free hota hai (fast) toh burst chala jaata hai aur jab busy
// // hota hai (slow) toh gap aa jaata hai, jo exactly "kabhi slow kabhi
// // fast" wala symptom deta hai. Yehi cheez ESP32 wale code mein
// // blocking I2S read + per-fragment delay naturally kar rahi thi.
// // Fallback duration agar kabhi timestamp available na ho (first chunk,
// // ya koi anomaly) — nominal 16kHz assumption, sirf as a safety default.
// #define CHUNK_DURATION_MS  (uint32_t)((CHUNK_SIZE / 2) * 1000UL / SAMPLE_RATE)

// // Kitna bhi ho jaaye, ek chunk ka gap itna kam ya itna zyada realistically
// // nahi ho sakta — agar timestamp se calculate kiya gap in bounds se bahar
// // nikle (jaise low-power wake ke turant baad, ya koi glitch), to hum
// // fallback duration use karte hain taaki koi ajeeb bahut lamba wait ya
// // zero-wait na ho jaaye.
// #define MIN_SANE_GAP_MS  8
// #define MAX_SANE_GAP_MS  40

// static uint32_t nextChunkDueMs = 0;
// static uint32_t lastCaptureUs = 0;
// static bool     haveLastCapture = false;

// void bleSendTask(void* pvParameters)
// {
//     AudioChunk chunk;

//     for (;;)
//     {
//         if (xQueueReceive(audioQueue, &chunk, pdMS_TO_TICKS(100)) == pdTRUE)
//         {
//             if (lowPowerMode) continue;
//             if (!deviceConnected) continue;

//             // --------------------------------------------------------
//             // REAL-TIME PACING: fixed 16ms maan lene ki jagah, mic ne
//             // asli mein is chunk aur pichle chunk ke beech kitna waqt
//             // liya tha (captureUs se), wahi gap yahan replay karo. Ye
//             // BLE/SoftDevice scheduling jitter ko bhi automatically
//             // absorb kar leta hai, kyunki hum "jaisa record hua waisa
//             // hi bhej rahe hain" — koi idealized assumption nahi.
//             // --------------------------------------------------------
//             uint32_t gapMs = CHUNK_DURATION_MS;   // safe default

//             if (haveLastCapture)
//             {
//                 uint32_t gapUs = chunk.captureUs - lastCaptureUs;  // wraparound-safe (unsigned)
//                 uint32_t candidateMs = gapUs / 1000UL;

//                 if (candidateMs >= MIN_SANE_GAP_MS && candidateMs <= MAX_SANE_GAP_MS)
//                 {
//                     gapMs = candidateMs;
//                 }
//                 // warna fallback (CHUNK_DURATION_MS) hi use hoga —
//                 // jaise low-power se wake hone ke baad ka pehla chunk.
//             }

//             lastCaptureUs = chunk.captureUs;
//             haveLastCapture = true;

//             uint32_t now = millis();

//             if (nextChunkDueMs == 0)
//             {
//                 nextChunkDueMs = now;   // pehla chunk turant bhejo
//             }

//             if (now < nextChunkDueMs)
//             {
//                 vTaskDelay(pdMS_TO_TICKS(nextChunkDueMs - now));
//             }
//             else if (now > nextChunkDueMs + 100)
//             {
//                 // Agar kisi wajah se (BLE disconnect glitch, PDM
//                 // restart, wgera) hum 100ms se zyada peeche reh gaye,
//                 // to purana schedule chhodo aur "abhi" se dobara shuru
//                 // karo — warna hum hamesha ke liye peeche hi rahenge
//                 // aur delay() calls jama hote jaate.
//                 nextChunkDueMs = now;
//             }

//             // --------------------------------------------------------
//             // FRAGMENTATION: is chunk ke andar fragments jitni jaldi
//             // ho sake bhejo (koi per-fragment delay nahi) — pacing
//             // sirf chunk-level par hai, fragment-level par nahi.
//             // --------------------------------------------------------
//             size_t maxPayload = AUDIO_CHUNK_PAYLOAD;

//             BLEConnection* conn = Bluefruit.Connection(activeConnHandle);
//             if (conn != NULL)
//             {
//                 uint16_t mtu = conn->getMtu();
//                 size_t usable = (mtu > 3) ? (size_t)(mtu - 3) : 20;
//                 if (usable < maxPayload) maxPayload = usable;
//             }
//             else
//             {
//                 maxPayload = 20;   // safe fallback = default un-negotiated MTU
//             }

//             size_t offset = 0;

//             while (offset < chunk.len)
//             {
//                 if (!deviceConnected || lowPowerMode) break;

//                 size_t currentLen =
//                     (chunk.len - offset < maxPayload)
//                     ? (chunk.len - offset)
//                     : maxPayload;

//                 bool sent = pAudioCharacteristic.notify(chunk.data + offset, currentLen);

//                 if (!sent)
//                 {
//                     // BLE stack ka internal HVN queue temporarily bhara
//                     // hai — backpressure hai, error nahi. Wahi fragment
//                     // dobara try karo, data kabhi drop mat karo.
//                     vTaskDelay(pdMS_TO_TICKS(2));
//                     continue;
//                 }

//                 offset += currentLen;
//             }

//             // Agla chunk uske ASLI recorded gap (gapMs) ke baad hi
//             // release hoga — chahe upar wala poora chunk 2ms mein
//             // nikal gaya ho ya 10ms mein. Ye fixed assumption ki
//             // jagah replay real capture timing use karta hai.
//             nextChunkDueMs += gapMs;
//         }
//     }
// }


// // ================================================================
// // TOUCH SLEEP / WAKE
// // ================================================================

// void configureTouchWakeup()
// {
//     pinMode(TOUCH_PIN, INPUT);
//     Serial.println("Touch pin configured (D1). SoftDevice auto-wakes on GPIO activity.");
// }

// void handleTouchControl()
// {
//     bool touched = (digitalRead(TOUCH_PIN) == TOUCH_ACTIVE);
//     unsigned long now = millis();

//     if (!touchWakeArmed)
//     {
//         if (!touched)
//         {
//             touchWakeArmed = true;
//             Serial.println("Touch released. Wake touch armed.");
//         }
//         return;
//     }

//     if (!touched) return;
//     if (now - lastTouchEvent < TOUCH_DEBOUNCE_MS) return;

//     lastTouchEvent = now;

//     if (!lowPowerMode)
//     {
//         Serial.println("TOUCH -> SLEEP");
//         lowPowerMode = true;
//         powerTransitionPending = true;
//         touchWakeArmed = false;
//     }
//     else
//     {
//         Serial.println("TOUCH -> WAKE");
//         lowPowerMode = false;
//         wakeRequested = true;
//         touchWakeArmed = false;
//     }
// }


// // ================================================================
// // LED BREATHING EFFECT
// // ================================================================

// void updateLedBreathing()
// {
//     if (lowPowerMode)
//     {
//         writeLed(0);
//         return;
//     }

//     unsigned long now = millis();
//     if (now - lastLedUpdate < LED_FADE_INTERVAL) return;
//     lastLedUpdate = now;

//     ledBrightness += ledFadeAmount;

//     if (ledBrightness >= 255)
//     {
//         ledBrightness = 255;
//         ledFadeAmount = -5;
//     }
//     else if (ledBrightness <= 0)
//     {
//         ledBrightness = 0;
//         ledFadeAmount = 5;
//     }

//     writeLed(ledBrightness);
// }


// // ================================================================
// // CHARGING STATUS LED BREATHING / SOLID (D3)
// // ================================================================

// void updateChargeLed()
// {
//     // nRF52840 ka hardware VBUS-detect register — batata hai ki
//     // charger/USB power abhi bhi physically connected hai ya nahi.
//     // CHG_STAT akela ye nahi bata sakta (Full-charge aur No-charger
//     // dono mein STAT = HIGH hi rehta hai), isliye VBUS check zaroori
//     // hai taaki charger nikalte hi LED turant OFF ho jaaye.
//     bool vbusPresent = (NRF_POWER->USBREGSTATUS & POWER_USBREGSTATUS_VBUSDETECT_Msk) != 0;

//     if (!vbusPresent)
//     {
//         // Charger nikla hua hai -> LED poori tarah OFF
//         chgLedBrightness = 0;
//         chgLedFadeAmount = 5;   // agli baar charging shuru ho to fade upar se hi start ho
//         writeChgLed(0);
//         return;
//     }

//     bool isCharging = (digitalRead(CHG_STAT_PIN) == LOW);   // Low = Charging

//     if (isCharging)
//     {
//         unsigned long now = millis();
//         if (now - lastChgLedUpdate < LED_FADE_INTERVAL) return;
//         lastChgLedUpdate = now;

//         chgLedBrightness += chgLedFadeAmount;

//         if (chgLedBrightness >= 255)
//         {
//             chgLedBrightness = 255;
//             chgLedFadeAmount = -5;
//         }
//         else if (chgLedBrightness <= 0)
//         {
//             chgLedBrightness = 0;
//             chgLedFadeAmount = 5;
//         }

//         writeChgLed(chgLedBrightness);
//     }
//     else
//     {
//         // VBUS hai lekin STAT = HIGH -> charging complete (Full) -> solid ON
//         chgLedBrightness = 255;
//         chgLedFadeAmount = -5;   // agli baar charging shuru ho to fade neeche se hi start ho
//         writeChgLed(255);
//     }
// }


// // ================================================================
// // ENTER / EXIT LOW POWER
// // ================================================================

// void enterLowPowerMode()
// {
//     Serial.println("================================");
//     Serial.println("ENTERING LOW POWER MODE");
//     Serial.println("================================");

//     if (bleSendTaskHandle != NULL) vTaskSuspend(bleSendTaskHandle);
//     if (audioQueue != NULL) xQueueReset(audioQueue);

//     stop_pdm();

//     writeLed(0);

//     Serial.println("PDM mic released.");
//     Serial.println("BLE remains active.");
//     Serial.println("SoftDevice automatic sleep will now take over.");

//     powerTransitionPending = false;
// }

// void exitLowPowerMode()
// {
//     Serial.println("================================");
//     Serial.println("EXITING LOW POWER MODE");
//     Serial.println("================================");

//     setup_pdm();

//     if (bleSendTaskHandle != NULL) vTaskResume(bleSendTaskHandle);

//     writeLed(0);
//     ledBrightness = 0;
//     ledFadeAmount = 5;

//     Serial.println("PDM mic restarted.");
//     Serial.println("Normal operation restored.");

//     wakeRequested = false;
// }


// // ================================================================
// // SETUP
// // ================================================================

// void setup()
// {
//     Serial.begin(115200);
//     delay(500);

//     Serial.println();
//     Serial.println("================================");
//     Serial.println("AURA PENDANT (XIAO nRF52840 Sense)");
//     Serial.println("BLE + PDM AUDIO + BATTERY");
//     Serial.println("APK LOW-POWER CONTROL");
//     Serial.println("================================");

//     // ------------------------------------------------------------
//     // LED
//     // ------------------------------------------------------------

//     pinMode(LED_PIN, OUTPUT);
//     writeLed(0);
//     ledBrightness = 0;
//     ledFadeAmount = 5;

//     // ------------------------------------------------------------
//     // CHARGING STATUS LED (D3)
//     // ------------------------------------------------------------

//     pinMode(CHG_LED_PIN, OUTPUT);
//     writeChgLed(0);

//     pinMode(CHG_STAT_PIN, INPUT);

//     pinMode(CHG_CTRL_PIN, OUTPUT);
//     digitalWrite(CHG_CTRL_PIN, HIGH);   // Fast Charge enable
//     Serial.println("Fast charging enabled (CHG_CTRL = HIGH).");

//     // ------------------------------------------------------------
//     // TOUCH
//     // ------------------------------------------------------------

//     configureTouchWakeup();
//     delay(1000);

//     // ------------------------------------------------------------
//     // ADC
//     // ------------------------------------------------------------

//     pinMode(VBAT_ENABLE, OUTPUT);
//     digitalWrite(VBAT_ENABLE, HIGH);   // start disabled
//     analogReadResolution(12);          // 0-4095, ESP32 code ke jaisa

//     // ------------------------------------------------------------
//     // RANDOM SEED (uECC RNG ke liye)
//     // ------------------------------------------------------------

//     randomSeed(analogRead(PIN_VBAT) ^ micros());
//     uECC_set_rng(&uecc_rng);

//     // ------------------------------------------------------------
//     // FAST PAIR KEY
//     // ------------------------------------------------------------

//     fastPairKeyLoaded = load_fastpair_key();

//     // ------------------------------------------------------------
//     // BATTERY FILTER INIT
//     // ------------------------------------------------------------

//     Serial.println("Initializing battery filter...");
//     for (int i = 0; i < FILTER_SAMPLES; i++)
//     {
//         getBatteryPercentage();
//         delay(10);
//     }

//     // ------------------------------------------------------------
//     // PDM MIC
//     // ------------------------------------------------------------

//     setup_pdm();

//     // ------------------------------------------------------------
//     // BLE
//     // ------------------------------------------------------------

//     setup_ble();

//     // ------------------------------------------------------------
//     // AUDIO QUEUE
//     // ------------------------------------------------------------

//     audioQueue = xQueueCreate(24, sizeof(AudioChunk));
//     if (audioQueue == NULL)
//     {
//         Serial.println("ERROR: Audio queue creation failed!");
//     }

//     // ------------------------------------------------------------
//     // BLE SEND TASK
//     // (PDM capture ka apna task nahi chahiye — onPDMdata() callback
//     //  hi seedha queue mein data daal deta hai)
//     // ------------------------------------------------------------

//     xTaskCreate(
//         bleSendTask,
//         "ble_send",
//         4096,
//         NULL,
//         1,
//         &bleSendTaskHandle
//     );

//     Serial.println();
//     Serial.println("================================");
//     Serial.println("LIVE STREAMING MODE READY");
//     Serial.println("APK / TOUCH POWER CONTROL:");
//     Serial.println("  SLEEP -> Low Power Mode");
//     Serial.println("  WAKE  -> Normal Mode");
//     Serial.println("  TOUCH -> Toggle Sleep/Wake");
//     Serial.println("================================");
// }


// // ================================================================
// // LOOP
// // ================================================================

// void loop()
// {
//     unsigned long currentMillis = millis();

//     handleTouchControl();
//     updateLedBreathing();
//     updateChargeLed();

//     // Connect hone ke turant baad (3 sec) MTU print kar do — battery
//     // cycle (10 sec) ka wait mat karo, taaki Serial Monitor mein
//     // turant dikh jaaye ki negotiation ho paayi ya nahi.
//     if (deviceConnected && !mtuDebugPrinted && (currentMillis - connectTimestamp > 3000))
//     {
//         BLEConnection* mtuConn = Bluefruit.Connection(activeConnHandle);
//         if (mtuConn != NULL)
//         {
//             Serial.println("================================");
//             Serial.printf("[DEBUG] Negotiated MTU after connect: %d bytes\n", mtuConn->getMtu());
//             Serial.println("================================");
//             mtuDebugPrinted = true;
//         }
//     }

//     if (lowPowerMode && powerTransitionPending)
//     {
//         enterLowPowerMode();
//     }

//     if (!lowPowerMode && wakeRequested)
//     {
//         exitLowPowerMode();
//     }

//     if (currentMillis - lastBatteryCheck >= BATTERY_INTERVAL)
//     {
//         lastBatteryCheck = currentMillis;

//         uint8_t batPercent = getBatteryPercentage();

//         if (deviceConnected)
//         {
//             blebas.write(batPercent);
//             blebas.notify(batPercent);
//             Serial.println("Battery level notified to client.");

//             BLEConnection* dbgConn = Bluefruit.Connection(activeConnHandle);
//             if (dbgConn != NULL)
//             {
//                 Serial.printf("[DEBUG] Current negotiated MTU: %d bytes\n", dbgConn->getMtu());
//             }
//         }
//     }

//     if (lowPowerMode)
//     {
//         // Manual light-sleep call ki zaroorat nahi — SoftDevice khud
//         // idle time mein CPU ko sleep karwa deta hai jab BLE stack
//         // ready hota hai. Hum sirf loop ko relax karte hain.
//         delay(100);
//         return;
//     }

//     delay(10);
// }

















///////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////









// #include <Arduino.h>
// #include <bluefruit.h>
// #include <PDM.h>

// #include <Adafruit_LittleFS.h>
// #include <InternalFileSystem.h>
// using namespace Adafruit_LittleFS_Namespace;

// #include <Crypto.h>
// #include <SHA256.h>
// #include <AES.h>
// #include <uECC.h>


// // ================================================================
// // CUSTOM BLE SERVICE (audio + text) — same UUIDs as original
// // ================================================================

// #define SERVICE_UUID   "12345678-1234-1234-1234-123456789abc"
// #define AUDIO_UUID     "12345678-1234-1234-1234-123456789abd"
// #define TEXT_UUID      "12345678-1234-1234-1234-123456789abe"

// BLEService        customService(SERVICE_UUID);
// BLECharacteristic pAudioCharacteristic(AUDIO_UUID);
// BLECharacteristic pTextCharacteristic(TEXT_UUID);

// volatile bool deviceConnected = false;
// volatile uint16_t activeConnHandle = BLE_CONN_HANDLE_INVALID;
// volatile unsigned long connectTimestamp = 0;
// volatile bool mtuDebugPrinted = false;


// // ================================================================
// // AUDIO
// // ================================================================

// #define AUDIO_CHUNK_PAYLOAD 90


// // ================================================================
// // BATTERY SERVICE (Adafruit's built-in Battery Service helper)
// // ================================================================

// BLEBas blebas;

// // XIAO nRF52840 (Sense) onboard battery-read pin + enable pin.
// // VBAT_ENABLE must be pulled LOW to close the resistor-divider
// // read circuit before analogRead(PIN_VBAT).
// #ifndef PIN_VBAT
// #define PIN_VBAT P0_31
// #endif
// #ifndef VBAT_ENABLE
// #define VBAT_ENABLE P0_14  // some cores name this P0_14 / VBAT_ENABLE
// #endif

// unsigned long lastBatteryCheck = 0;
// const unsigned long BATTERY_INTERVAL = 10000;


// // ================================================================
// // BATTERY FILTER
// // ================================================================

// #define FILTER_SAMPLES 30
// uint16_t adcSamplesHistory[FILTER_SAMPLES] = {0};
// int historyIndex = 0;
// bool historyFull = false;


// // ================================================================
// // GOOGLE FAST PAIR
// // ================================================================

// #define FASTPAIR_SERVICE_UUID_16   0xFE2C

// #define MODEL_ID_CHAR_UUID \
//         "FE2C1233-8366-4814-8EB0-01DE32100BEA"

// #define KEYBASED_PAIRING_CHAR_UUID \
//         "FE2C1234-8366-4814-8EB0-01DE32100BEA"

// #define PASSKEY_CHAR_UUID \
//         "FE2C1235-8366-4814-8EB0-01DE32100BEA"

// #define ACCOUNTKEY_CHAR_UUID \
//         "FE2C1236-8366-4814-8EB0-01DE32100BEA"

// const uint8_t MODEL_ID[3] = { 0x23, 0xD0, 0xBB };

// BLEService        fastPairService(FASTPAIR_SERVICE_UUID_16);
// BLECharacteristic pModelIdChar(MODEL_ID_CHAR_UUID);
// BLECharacteristic pKeyBasedPairingChar(KEYBASED_PAIRING_CHAR_UUID);
// BLECharacteristic pPasskeyChar(PASSKEY_CHAR_UUID);
// BLECharacteristic pAccountKeyChar(ACCOUNTKEY_CHAR_UUID);

// #define ANTISPOOF_PRIVKEY_LEN 32
// uint8_t antiSpoofingPrivateKey[ANTISPOOF_PRIVKEY_LEN];
// bool fastPairKeyLoaded = false;


// // ================================================================
// // PDM MICROPHONE (onboard MP34DT05, INMP441 ki jagah)
// // ================================================================

// #define SAMPLE_RATE   16000
// #define CHUNK_SIZE    512     // bytes (256 x int16 samples)

// struct AudioChunk
// {
//     uint8_t data[CHUNK_SIZE];
//     size_t len;
//     uint32_t captureUs;   // micros() jab ye chunk poora hua tha (real mic timing)
// };

// QueueHandle_t audioQueue = NULL;
// TaskHandle_t  bleSendTaskHandle = NULL;

// static int16_t pdmRawBuffer[CHUNK_SIZE / 2];
// volatile bool pdmRunning = false;


// // ================================================================
// // POWER MANAGEMENT
// // ================================================================

// volatile bool lowPowerMode = false;
// volatile bool powerTransitionPending = false;
// volatile bool wakeRequested = false;

// // NOTE: nRF52840 ke saath jab BLE SoftDevice active hota hai, CPU
// // automatically har idle moment par sleep (WFE) mein chala jaata hai —
// // ESP32 ke esp_pm_configure()/light-sleep jaisa manual config karne ki
// // zaroorat nahi. Hum sirf audio/PDM peripheral ko on/off karke power
// // bachate hain, jaisa neeche enterLowPowerMode()/exitLowPowerMode() mein
// // hai.


// // ================================================================
// // TOUCH CONTROL
// // ================================================================

// #define TOUCH_PIN D1        // TTP223 OUT -> XIAO D1 se connect karein
// #define TOUCH_ACTIVE HIGH

// volatile bool touchWakeArmed = true;
// volatile bool touchControlEnabled = false;   // APK se TOUCH_ON / TOUCH_OFF se control hota hai — default OFF
// unsigned long lastTouchEvent = 0;
// const unsigned long TOUCH_DEBOUNCE_MS = 300;


// // ================================================================
// // LED
// // ================================================================

// // XIAO nRF52840 Sense ka onboard LED (LED_BUILTIN) active-LOW hota hai.
// #define LED_PIN D2
// #define LED_ACTIVE_LOW false


// int ledBrightness = -10;
// int ledFadeAmount = 5;
// unsigned long lastLedUpdate = 0;
// const unsigned long LED_FADE_INTERVAL = 100;

// void writeLed(int brightness)
// {
//     int duty = LED_ACTIVE_LOW ? (255 - brightness) : brightness;
//     analogWrite(LED_PIN, duty);
// }


// // ================================================================
// // CHARGING STATUS LED (D3)
// // ================================================================
// #define CHG_LED_PIN   D3
// #define CHG_STAT_PIN  NRF_GPIO_PIN_MAP(0, 17)   // BQ25101 STAT: LOW = Charging, HIGH = Full/Idle
// #define CHG_CTRL_PIN  NRF_GPIO_PIN_MAP(0, 13)   // BQ25101 CHG_CTRL: HIGH = Fast Charge, LOW = Std Charge

// int chgLedBrightness = 0;
// int chgLedFadeAmount = 5;
// unsigned long lastChgLedUpdate = 0;

// void writeChgLed(int brightness)
// {
//     analogWrite(CHG_LED_PIN, brightness);
// }


// // ================================================================
// // FAST PAIR KEY STORAGE (InternalFS ki jagah ESP32 ke Preferences ki)
// // ================================================================

// void provision_fastpair_key(const uint8_t* key, size_t len)
// {
//     InternalFS.begin();

//     File file(InternalFS);
//     file.open("/fp_priv.bin", FILE_O_WRITE);
//     file.write(key, len);
//     file.close();

//     Serial.println("Fast Pair private key stored in InternalFS.");
// }

// bool load_fastpair_key()
// {
//     InternalFS.begin();

//     File file(InternalFS);
//     if (!file.open("/fp_priv.bin", FILE_O_READ))
//     {
//         Serial.println("WARNING: Fast Pair key not provisioned yet.");
//         return false;
//     }

//     int32_t n = file.read(antiSpoofingPrivateKey, ANTISPOOF_PRIVKEY_LEN);
//     file.close();

//     if (n != ANTISPOOF_PRIVKEY_LEN)
//     {
//         Serial.println("WARNING: Fast Pair key length mismatch.");
//         return false;
//     }

//     return true;
// }


// // ================================================================
// // CRYPTO - ECDH (micro-ecc, secp256r1) — mbedtls ecdh ki jagah
// // ================================================================

// static int uecc_rng(uint8_t* dest, unsigned size)
// {
//     for (unsigned i = 0; i < size; i++)
//     {
//         dest[i] = (uint8_t)random(0, 256);
//     }
//     return 1;
// }

// bool derive_shared_secret(
//     const uint8_t* peerPublicKey65,  // 0x04 || X(32) || Y(32) format
//     size_t peerPubLen,
//     uint8_t* sharedSecretOut,        // 32 bytes out
//     size_t* outLen
// )
// {
//     if (peerPubLen != 65 || peerPublicKey65[0] != 0x04)
//     {
//         Serial.println("ECDH: unexpected public key format");
//         return false;
//     }

//     // micro-ecc wants raw X||Y (64 bytes), no 0x04 prefix.
//     const uint8_t* rawXY = peerPublicKey65 + 1;

//     const struct uECC_Curve_t* curve = uECC_secp256r1();

//     int ok = uECC_shared_secret(
//         rawXY,
//         antiSpoofingPrivateKey,
//         sharedSecretOut,
//         curve
//     );

//     if (!ok)
//     {
//         Serial.println("ECDH: shared secret computation failed");
//         return false;
//     }

//     *outLen = 32;
//     return true;
// }


// // ================================================================
// // SHA256 (Crypto library)
// // ================================================================

// void sha256_hash(const uint8_t* data, size_t len, uint8_t out[32])
// {
//     SHA256 sha;
//     sha.reset();
//     sha.update(data, len);
//     sha.finalize(out, 32);
// }


// // ================================================================
// // AES ECB (Crypto library, AES128)
// // ================================================================

// void aes_ecb_decrypt(const uint8_t key[16], const uint8_t in[16], uint8_t out[16])
// {
//     AES128 aes;
//     aes.setKey(key, 16);
//     aes.decryptBlock(out, in);
// }

// void aes_ecb_encrypt(const uint8_t key[16], const uint8_t in[16], uint8_t out[16])
// {
//     AES128 aes;
//     aes.setKey(key, 16);
//     aes.encryptBlock(out, in);
// }


// // ================================================================
// // BATTERY
// // ================================================================

// uint8_t getBatteryPercentage()
// {
//     digitalWrite(VBAT_ENABLE, LOW);   // divider circuit close karo
//     delayMicroseconds(200);

//     uint32_t currentSum = 0;
//     for (int i = 0; i < 15; i++)
//     {
//         currentSum += analogRead(PIN_VBAT);
//         delayMicroseconds(500);
//     }

//     uint16_t currentAverageSample = currentSum / 15;

//     adcSamplesHistory[historyIndex] = currentAverageSample;
//     historyIndex = (historyIndex + 1) % FILTER_SAMPLES;
//     if (historyIndex == 0) historyFull = true;

//     uint32_t totalHistorySum = 0;
//     int samplesCount = historyFull ? FILTER_SAMPLES : historyIndex;
//     if (samplesCount <= 0) samplesCount = 1;

//     for (int i = 0; i < samplesCount; i++)
//     {
//         totalHistorySum += adcSamplesHistory[i];
//     }

//     float rawValue = (float)totalHistorySum / samplesCount;

//     // nRF52840 ADC: analogReadResolution(12) set kiya hai setup() mein,
//     // isliye max 4095 hi rahega, jaisa ESP32 wale code mein tha.
//     // XIAO Sense ka onboard voltage divider ~ (1M / 510k) hai aur ADC
//     // reference 3.6V hota hai by default — neeche wala calibration
//     // factor apni multimeter reading se fine-tune kar lena.
//     // const float ADC_REF_VOLTAGE = 3.6f;
//     // const float DIVIDER_RATIO   = 1.403f; // XIAO Sense datasheet approx
//     // const float ADC_CALIBRATION = 1.0f;   // apni measured value se adjust karein



//     // const float ADC_REF_VOLTAGE = 3.6f;
//     // const float DIVIDER_RATIO   = 2.9608f; // (R16 + R17) / R17 = (1M + 510k) / 510k
//     // const float ADC_CALIBRATION = 1.0f;   // apni measured value se adjust karein



// const float ADC_REF_VOLTAGE = 3.6f;
// const float DIVIDER_RATIO   = 2.9608f;
// const float ADC_CALIBRATION = 1.022f;


//     float pinVoltage = ((rawValue * ADC_REF_VOLTAGE) / 4095.0f) * ADC_CALIBRATION;
//     float batteryVoltage = pinVoltage * DIVIDER_RATIO;

//     int percentage;

//     if (batteryVoltage >= 4.20f) percentage = 100;
//     else if (batteryVoltage >= 4.15f) percentage = 95 + (int)(((batteryVoltage - 4.15f) / 0.05f) * 5.0f);
//     else if (batteryVoltage >= 4.10f) percentage = 90 + (int)(((batteryVoltage - 4.10f) / 0.05f) * 5.0f);
//     else if (batteryVoltage >= 4.00f) percentage = 80 + (int)(((batteryVoltage - 4.00f) / 0.10f) * 10.0f);
//     else if (batteryVoltage >= 3.90f) percentage = 65 + (int)(((batteryVoltage - 3.90f) / 0.10f) * 15.0f);
//     else if (batteryVoltage >= 3.80f) percentage = 45 + (int)(((batteryVoltage - 3.80f) / 0.10f) * 20.0f);
//     else if (batteryVoltage >= 3.70f) percentage = 25 + (int)(((batteryVoltage - 3.70f) / 0.10f) * 20.0f);
//     else if (batteryVoltage >= 3.60f) percentage = 10 + (int)(((batteryVoltage - 3.60f) / 0.10f) * 15.0f);
//     else if (batteryVoltage >= 3.30f) percentage = (int)(((batteryVoltage - 3.30f) / 0.30f) * 10.0f);
//     else percentage = 0;

//     if (percentage > 100) percentage = 100;
//     if (percentage < 0) percentage = 0;

//     digitalWrite(VBAT_ENABLE, HIGH);  // divider band karke leakage current bachao

//     Serial.printf(
//         "[BATTERY] Raw ADC: %.1f | Battery: %.2fV | %d%%\n",
//         rawValue, batteryVoltage, percentage
//     );

//     return (uint8_t)percentage;
// }


// // ================================================================
// // BLE CONNECT / DISCONNECT CALLBACKS
// // ================================================================

// void connect_callback(uint16_t conn_handle)
// {
//     deviceConnected = true;
//     activeConnHandle = conn_handle;
//     connectTimestamp = millis();
//     mtuDebugPrinted = false;
//     Serial.println("Client Connected");

//     // APK khud MTU request nahi karta toh yahan se proactively maango,
//     // warna default 23-byte MTU par 180-byte audio notify() silently
//     // fail ho jaata hai.
//     BLEConnection* conn = Bluefruit.Connection(conn_handle);
//     if (conn != NULL)
//     {
//         conn->requestMtuExchange(247);
//         conn->requestDataLengthUpdate();
//         Serial.println("Requested MTU exchange (247) + data length update.");
//     }
// }

// void disconnect_callback(uint16_t conn_handle, uint8_t reason)
// {
//     deviceConnected = false;
//     activeConnHandle = BLE_CONN_HANDLE_INVALID;
//     Serial.println("Client Disconnected");
//     // Bluefruit.Advertising.restartOnDisconnect(true) already restarts
//     // advertising automatically — koi manual call ki zaroorat nahi.
// }


// // ================================================================
// // TEXT / APK CALLBACK
// // ================================================================

// void text_write_callback(uint16_t conn_hdl, BLECharacteristic* chr, uint8_t* data, uint16_t len)
// {
//     if (len == 0) return;

//     // nRF52 core ke WString.h mein String(const char*, length) overload
//     // nahi hai (ESP32 core mein hota hai), isliye pehle null-terminated
//     // buffer banao.
//     char buf[65];
//     size_t copyLen = (len < sizeof(buf) - 1) ? len : (sizeof(buf) - 1);
//     memcpy(buf, data, copyLen);
//     buf[copyLen] = '\0';

//     String value(buf);
//     value.trim();

//     Serial.print("BLE command received: [");
//     Serial.print(value);
//     Serial.println("]");

//     if (value.equalsIgnoreCase("SLEEP"))
//     {
//         Serial.println("SLEEP command received.");
//         if (!lowPowerMode)
//         {
//             lowPowerMode = true;
//             powerTransitionPending = true;
//             Serial.println("Entering low-power mode...");
//         }
//         return;
//     }

//     if (value.equalsIgnoreCase("WAKE"))
//     {
//         Serial.println("WAKE command received.");
//         if (lowPowerMode)
//         {
//             lowPowerMode = false;
//             wakeRequested = true;
//             Serial.println("Leaving low-power mode...");
//         }
//         return;
//     }

//     if (value.equalsIgnoreCase("TOUCH_ON"))
//     {
//         touchControlEnabled = true;
//         Serial.println("Touch control ENABLED.");
//         return;
//     }

//     if (value.equalsIgnoreCase("TOUCH_OFF"))
//     {
//         touchControlEnabled = false;
//         Serial.println("Touch control DISABLED.");
//         return;
//     }

//     Serial.print("Transcription Update: ");
//     Serial.println(value.c_str());
// }


// // ================================================================
// // FAST PAIR - KEY BASED PAIRING
// // ================================================================

// void keybased_pairing_write_callback(uint16_t conn_hdl, BLECharacteristic* chr, uint8_t* data, uint16_t len)
// {
//     if (!fastPairKeyLoaded)
//     {
//         Serial.println("ERROR: Fast Pair key not loaded.");
//         return;
//     }

//     Serial.printf("KeyBasedPairing write received, %d bytes\n", len);

//     if (len < (16 + 65))
//     {
//         Serial.println("ERROR: Unexpected payload length.");
//         return;
//     }

//     const uint8_t* encryptedRequest = data;
//     const uint8_t* peerPublicKey = data + 16;
//     size_t peerPubLen = 65;

//     uint8_t sharedSecret[32];
//     size_t sharedLen = 0;

//     if (!derive_shared_secret(peerPublicKey, peerPubLen, sharedSecret, &sharedLen))
//     {
//         Serial.println("ERROR: ECDH failed.");
//         return;
//     }

//     uint8_t aesKey[32];
//     sha256_hash(sharedSecret, sharedLen, aesKey);

//     uint8_t decrypted[16];
//     aes_ecb_decrypt(aesKey, encryptedRequest, decrypted);

//     Serial.print("Decrypted request type byte: 0x");
//     Serial.println(decrypted[0], HEX);

//     uint8_t response[16] = {0};
//     response[0] = 0x01;

//     uint8_t encryptedResponse[16];
//     aes_ecb_encrypt(aesKey, response, encryptedResponse);

//     pKeyBasedPairingChar.notify(encryptedResponse, 16);

//     Serial.println("Key-based Pairing response sent.");
// }


// // ================================================================
// // FAST PAIR - PASSKEY
// // ================================================================

// void passkey_write_callback(uint16_t conn_hdl, BLECharacteristic* chr, uint8_t* data, uint16_t len)
// {
//     Serial.printf("Passkey characteristic write, %d bytes\n", len);
// }


// // ================================================================
// // FAST PAIR - ACCOUNT KEY
// // ================================================================

// void accountkey_write_callback(uint16_t conn_hdl, BLECharacteristic* chr, uint8_t* data, uint16_t len)
// {
//     if (len != 16)
//     {
//         Serial.println("ERROR: Unexpected Account Key length.");
//         return;
//     }

//     Serial.println("Account Key received, storing to InternalFS.");

//     InternalFS.begin();
//     File file(InternalFS);
//     file.open("/fp_account0.bin", FILE_O_WRITE);
//     file.write(data, 16);
//     file.close();
// }


// // ================================================================
// // PDM MIC SETUP (I2S ki jagah — onboard MP34DT05)
// // ================================================================

// // Staging buffer: PDM.available() har callback mein alag-alag amount
// // return karta hai (kabhi kam, kabhi zyada). Pehle hum jo bhi mila
// // wahi ek variable-length "chunk" bana kar BLE pe bhej dete the — iska
// // matlab har BLE packet mein audio ki duration alag-alag hoti thi.
// // Agar receiving app fixed-duration frames maan kar play karta hai, to
// // yehi cheez "kabhi fast kabhi slow" drift paida karti hai.
// //
// // Fix: samples ko yahan accumulate karo, aur sirf poore CHUNK_SIZE
// // (fixed 512 bytes = exactly 16ms @ 16kHz mono) ke frame hi queue
// // mein daalo. Bacha hua partial data agle callback ke liye rakha
// // jaata hai.
// static uint8_t pdmStagingBuffer[CHUNK_SIZE];
// static size_t  pdmStagingLen = 0;

// void onPDMdata()
// {
//     int bytesAvailable = PDM.available();
//     if (bytesAvailable <= 0) return;

//     if (bytesAvailable > (int)sizeof(pdmRawBuffer))
//     {
//         bytesAvailable = sizeof(pdmRawBuffer);
//     }

//     PDM.read(pdmRawBuffer, bytesAvailable);

//     if (lowPowerMode || !pdmRunning)
//     {
//         pdmStagingLen = 0;   // stale audio ko discard karo, mismatch na ho
//         return;
//     }

//     const uint8_t* src = (const uint8_t*)pdmRawBuffer;
//     size_t srcLen = (size_t)bytesAvailable;
//     size_t srcOffset = 0;

//     while (srcOffset < srcLen)
//     {
//         size_t spaceLeft = CHUNK_SIZE - pdmStagingLen;
//         size_t copyNow = (srcLen - srcOffset < spaceLeft)
//                          ? (srcLen - srcOffset)
//                          : spaceLeft;

//         memcpy(pdmStagingBuffer + pdmStagingLen, src + srcOffset, copyNow);
//         pdmStagingLen += copyNow;
//         srcOffset += copyNow;

//         if (pdmStagingLen == CHUNK_SIZE)
//         {
//             AudioChunk chunk;
//             chunk.len = CHUNK_SIZE;
//             chunk.captureUs = micros();   // asli mic timing yahin record hoti hai
//             memcpy(chunk.data, pdmStagingBuffer, CHUNK_SIZE);
//             pdmStagingLen = 0;

//             if (audioQueue != NULL)
//             {
//                 // PDM callback FreeRTOS task-context mein chalta hai
//                 // (ISR nahi), isliye normal xQueueSend safe hai.
//                 if (xQueueSend(audioQueue, &chunk, 0) != pdTRUE)
//                 {
//                     // Queue bhari hai — sabse purana chunk drop karke
//                     // is naye ko jagah do, taaki latency badhti na
//                     // jaaye (bacha hua backlog hi "fast catch-up" wala
//                     // symptom deta hai).
//                     AudioChunk discard;
//                     xQueueReceive(audioQueue, &discard, 0);
//                     xQueueSend(audioQueue, &chunk, 0);
//                 }
//             }
//         }
//     }
// }

// bool setup_pdm()
// {
//     Serial.println("Starting PDM mic...");

//     pdmStagingLen = 0;   // purana partial-frame data kabhi carry na ho

//     PDM.onReceive(onPDMdata);
//     PDM.setBufferSize(CHUNK_SIZE);

//     if (!PDM.begin(1, SAMPLE_RATE))   // mono, 16 kHz
//     {
//         Serial.println("PDM init failed!");
//         pdmRunning = false;
//         return false;
//     }

//     pdmRunning = true;
//     Serial.println("PDM mic started.");
//     return true;
// }

// void stop_pdm()
// {
//     if (!pdmRunning) return;

//     Serial.println("Stopping PDM mic for low power...");
//     PDM.end();
//     pdmRunning = false;
//     Serial.println("PDM mic stopped.");
// }


// // ================================================================
// // BLE SETUP
// // ================================================================

// void setup_ble()
// {
//     // IMPORTANT: nRF52/Bluefruit default ATT MTU is only 23 bytes
//     // (~20 bytes usable payload). ESP32 code used
//     // BLEDevice::setMTU(247) — yeh uska equivalent hai. Isko
//     // Bluefruit.begin() se PEHLE call karna zaroori hai.
//     // Adafruit ke apne streaming/high-throughput examples mein yeh call
//     // hamesha configPrphConn se PEHLE hoti hai — bina iske SoftDevice
//     // zyada bandwidth ke liye internal buffers reserve nahi karta, aur
//     // MTU 247 negotiate hone ke baad bhi actual throughput chhota rehta
//     // hai. Yeh maine pehle miss kar diya tha.
//     Bluefruit.configPrphBandwidth(BANDWIDTH_MAX);

//     Bluefruit.configPrphConn(
//         247,                                  // max MTU we'll support
//         BLE_GAP_EVENT_LENGTH_MIN,
//         20,                                   // bigger HVN notify queue (was: default ~5)
//         1                                     // max peripheral connections
//     );

//     // Audio streaming ke liye tight connection interval maangna zaroori
//     // hai — agar phone slow/default interval par settle ho jaaye
//     // (Android kabhi kabhi 30-50ms default use karta hai), to BLE radio
//     // ko itni baar airtime hi nahi milti ki 32KB/sec audio real-time
//     // mein nikal sake, aur queue peeche jama hoti jaati hai. Ye sirf
//     // hamari "preference" hai — phone final interval decide karta hai.
//     Bluefruit.Periph.setConnInterval(6, 12); // 7.5ms - 15ms

//     // NOTE: original ESP32 code kabhi connection interval ya PHY force
//     // nahi karta tha — sirf default negotiation par chalta tha. Yahan
//     // bhi wahi rakha hai; central (phone) jo bhi interval propose kare
//     // wahi accept karte hain, taaki koi renegotiation instability na ho.

//     Bluefruit.begin();
//     Bluefruit.autoConnLed(false);   // onboard blue LED ka auto blink/connect indicator band karo
//     Bluefruit.setTxPower(4);
//     Bluefruit.setName("Aura Pendant");

//     Bluefruit.Periph.setConnectCallback(connect_callback);
//     Bluefruit.Periph.setDisconnectCallback(disconnect_callback);

//     // ------------------------------------------------------------
//     // CUSTOM SERVICE
//     // ------------------------------------------------------------

//     customService.begin();

//     pAudioCharacteristic.setProperties(CHR_PROPS_NOTIFY);
//     pAudioCharacteristic.setPermission(SECMODE_OPEN, SECMODE_NO_ACCESS);
//     pAudioCharacteristic.setMaxLen(AUDIO_CHUNK_PAYLOAD);
//     pAudioCharacteristic.begin();

//     pTextCharacteristic.setProperties(CHR_PROPS_WRITE);
//     pTextCharacteristic.setPermission(SECMODE_NO_ACCESS, SECMODE_OPEN);
//     pTextCharacteristic.setMaxLen(64);
//     pTextCharacteristic.setWriteCallback(text_write_callback);
//     pTextCharacteristic.begin();

//     // ------------------------------------------------------------
//     // BATTERY SERVICE (Adafruit built-in helper — 0x180F/0x2A19)
//     // ------------------------------------------------------------

//     blebas.begin();
//     blebas.write(getBatteryPercentage());

//     // ------------------------------------------------------------
//     // FAST PAIR SERVICE
//     // ------------------------------------------------------------

//     fastPairService.begin();

//     pModelIdChar.setProperties(CHR_PROPS_READ);
//     pModelIdChar.setPermission(SECMODE_OPEN, SECMODE_NO_ACCESS);
//     pModelIdChar.setFixedLen(3);
//     pModelIdChar.begin();
//     pModelIdChar.write(MODEL_ID, 3);

//     pKeyBasedPairingChar.setProperties(CHR_PROPS_WRITE | CHR_PROPS_NOTIFY);
//     pKeyBasedPairingChar.setPermission(SECMODE_OPEN, SECMODE_OPEN);
//     pKeyBasedPairingChar.setMaxLen(81);
//     pKeyBasedPairingChar.setWriteCallback(keybased_pairing_write_callback);
//     pKeyBasedPairingChar.begin();

//     pPasskeyChar.setProperties(CHR_PROPS_WRITE | CHR_PROPS_NOTIFY);
//     pPasskeyChar.setPermission(SECMODE_OPEN, SECMODE_OPEN);
//     pPasskeyChar.setMaxLen(16);
//     pPasskeyChar.setWriteCallback(passkey_write_callback);
//     pPasskeyChar.begin();

//     pAccountKeyChar.setProperties(CHR_PROPS_WRITE);
//     pAccountKeyChar.setPermission(SECMODE_NO_ACCESS, SECMODE_OPEN);
//     pAccountKeyChar.setMaxLen(16);
//     pAccountKeyChar.setWriteCallback(accountkey_write_callback);
//     pAccountKeyChar.begin();

//     // ------------------------------------------------------------
//     // ADVERTISING
//     // ------------------------------------------------------------

//     Bluefruit.Advertising.addFlags(BLE_GAP_ADV_FLAGS_LE_ONLY_GENERAL_DISC_MODE);

//     // Fast Pair service-data: type 0x16, UUID16 (LE) + Model ID (3 bytes)
//     uint8_t fpAdvData[6];
//     fpAdvData[0] = (uint8_t)(FASTPAIR_SERVICE_UUID_16 & 0xFF);
//     fpAdvData[1] = (uint8_t)(FASTPAIR_SERVICE_UUID_16 >> 8);
//     fpAdvData[2] = MODEL_ID[0];
//     fpAdvData[3] = MODEL_ID[1];
//     fpAdvData[4] = MODEL_ID[2];
//     Bluefruit.Advertising.addData(BLE_GAP_AD_TYPE_SERVICE_DATA, fpAdvData, 5);

//     Bluefruit.Advertising.addTxPower();
//     Bluefruit.Advertising.addService(customService);

//     // FIX: Device name "Aura Pendant" show nahi ho raha tha kyunki
//     // main advertising packet ki 31-byte limit already flags + Fast
//     // Pair service-data + TX power + custom 128-bit service UUID se
//     // hi bhar chuki thi — naam ke liye koi jagah bachi hi nahi thi,
//     // isliye woh silently drop ho jaata tha aur scanner "Unknown
//     // Device" dikhata tha. Scan response packet ka apna alag 31-byte
//     // budget hota hai, isliye naam wahan daal rahe hain.
//     Bluefruit.ScanResponse.addName();

//     Bluefruit.Advertising.restartOnDisconnect(true);
//     Bluefruit.Advertising.setInterval(32, 244);
//     Bluefruit.Advertising.setFastTimeout(30);
//     Bluefruit.Advertising.start(0);

//     Serial.println("Advertising and Services loaded successfully.");
// }


// // ================================================================
// // BLE SEND TASK (audio queue -> notify, same as original)
// // ================================================================

// // CHUNK_SIZE (512 bytes) = 256 samples @ 16kHz mono 16-bit = bilkul
// // 16ms ka audio. Ye chunk kitni bhi tezi se BLE radio bhej sakta ho,
// // use HAMESHA 16ms ke fasle par hi "release" karna hai — warna jab
// // radio free hota hai (fast) toh burst chala jaata hai aur jab busy
// // hota hai (slow) toh gap aa jaata hai, jo exactly "kabhi slow kabhi
// // fast" wala symptom deta hai. Yehi cheez ESP32 wale code mein
// // blocking I2S read + per-fragment delay naturally kar rahi thi.
// // Fallback duration agar kabhi timestamp available na ho (first chunk,
// // ya koi anomaly) — nominal 16kHz assumption, sirf as a safety default.
// #define CHUNK_DURATION_MS  (uint32_t)((CHUNK_SIZE / 2) * 1000UL / SAMPLE_RATE)

// // Kitna bhi ho jaaye, ek chunk ka gap itna kam ya itna zyada realistically
// // nahi ho sakta — agar timestamp se calculate kiya gap in bounds se bahar
// // nikle (jaise low-power wake ke turant baad, ya koi glitch), to hum
// // fallback duration use karte hain taaki koi ajeeb bahut lamba wait ya
// // zero-wait na ho jaaye.
// #define MIN_SANE_GAP_MS  8
// #define MAX_SANE_GAP_MS  40

// static uint32_t nextChunkDueMs = 0;
// static uint32_t lastCaptureUs = 0;
// static bool     haveLastCapture = false;

// void bleSendTask(void* pvParameters)
// {
//     AudioChunk chunk;

//     for (;;)
//     {
//         if (xQueueReceive(audioQueue, &chunk, pdMS_TO_TICKS(100)) == pdTRUE)
//         {
//             if (lowPowerMode) continue;
//             if (!deviceConnected) continue;

//             // --------------------------------------------------------
//             // REAL-TIME PACING: fixed 16ms maan lene ki jagah, mic ne
//             // asli mein is chunk aur pichle chunk ke beech kitna waqt
//             // liya tha (captureUs se), wahi gap yahan replay karo. Ye
//             // BLE/SoftDevice scheduling jitter ko bhi automatically
//             // absorb kar leta hai, kyunki hum "jaisa record hua waisa
//             // hi bhej rahe hain" — koi idealized assumption nahi.
//             // --------------------------------------------------------
//             uint32_t gapMs = CHUNK_DURATION_MS;   // safe default

//             if (haveLastCapture)
//             {
//                 uint32_t gapUs = chunk.captureUs - lastCaptureUs;  // wraparound-safe (unsigned)
//                 uint32_t candidateMs = gapUs / 1000UL;

//                 if (candidateMs >= MIN_SANE_GAP_MS && candidateMs <= MAX_SANE_GAP_MS)
//                 {
//                     gapMs = candidateMs;
//                 }
//                 // warna fallback (CHUNK_DURATION_MS) hi use hoga —
//                 // jaise low-power se wake hone ke baad ka pehla chunk.
//             }

//             lastCaptureUs = chunk.captureUs;
//             haveLastCapture = true;

//             uint32_t now = millis();

//             if (nextChunkDueMs == 0)
//             {
//                 nextChunkDueMs = now;   // pehla chunk turant bhejo
//             }

//             if (now < nextChunkDueMs)
//             {
//                 vTaskDelay(pdMS_TO_TICKS(nextChunkDueMs - now));
//             }
//             else if (now > nextChunkDueMs + 100)
//             {
//                 // Agar kisi wajah se (BLE disconnect glitch, PDM
//                 // restart, wgera) hum 100ms se zyada peeche reh gaye,
//                 // to purana schedule chhodo aur "abhi" se dobara shuru
//                 // karo — warna hum hamesha ke liye peeche hi rahenge
//                 // aur delay() calls jama hote jaate.
//                 nextChunkDueMs = now;
//             }

//             // --------------------------------------------------------
//             // FRAGMENTATION: is chunk ke andar fragments jitni jaldi
//             // ho sake bhejo (koi per-fragment delay nahi) — pacing
//             // sirf chunk-level par hai, fragment-level par nahi.
//             // --------------------------------------------------------
//             size_t maxPayload = AUDIO_CHUNK_PAYLOAD;

//             BLEConnection* conn = Bluefruit.Connection(activeConnHandle);
//             if (conn != NULL)
//             {
//                 uint16_t mtu = conn->getMtu();
//                 size_t usable = (mtu > 3) ? (size_t)(mtu - 3) : 20;
//                 if (usable < maxPayload) maxPayload = usable;
//             }
//             else
//             {
//                 maxPayload = 20;   // safe fallback = default un-negotiated MTU
//             }

//             size_t offset = 0;

//             while (offset < chunk.len)
//             {
//                 if (!deviceConnected || lowPowerMode) break;

//                 size_t currentLen =
//                     (chunk.len - offset < maxPayload)
//                     ? (chunk.len - offset)
//                     : maxPayload;

//                 bool sent = pAudioCharacteristic.notify(chunk.data + offset, currentLen);

//                 if (!sent)
//                 {
//                     // BLE stack ka internal HVN queue temporarily bhara
//                     // hai — backpressure hai, error nahi. Wahi fragment
//                     // dobara try karo, data kabhi drop mat karo.
//                     vTaskDelay(pdMS_TO_TICKS(2));
//                     continue;
//                 }

//                 offset += currentLen;
//             }

//             // Agla chunk uske ASLI recorded gap (gapMs) ke baad hi
//             // release hoga — chahe upar wala poora chunk 2ms mein
//             // nikal gaya ho ya 10ms mein. Ye fixed assumption ki
//             // jagah replay real capture timing use karta hai.
//             nextChunkDueMs += gapMs;
//         }
//     }
// }


// // ================================================================
// // TOUCH SLEEP / WAKE
// // ================================================================

// void configureTouchWakeup()
// {
//     pinMode(TOUCH_PIN, INPUT);
//     Serial.println("Touch pin configured (D1). SoftDevice auto-wakes on GPIO activity.");
// }

// void handleTouchControl()
// {
//     if (!touchControlEnabled) return;   // APK se disable kiya hua hai -> touch bilkul ignore

//     bool touched = (digitalRead(TOUCH_PIN) == TOUCH_ACTIVE);
//     unsigned long now = millis();

//     if (!touchWakeArmed)
//     {
//         if (!touched)
//         {
//             touchWakeArmed = true;
//             Serial.println("Touch released. Wake touch armed.");
//         }
//         return;
//     }

//     if (!touched) return;
//     if (now - lastTouchEvent < TOUCH_DEBOUNCE_MS) return;

//     lastTouchEvent = now;

//     if (!lowPowerMode)
//     {
//         Serial.println("TOUCH -> SLEEP");
//         lowPowerMode = true;
//         powerTransitionPending = true;
//         touchWakeArmed = false;
//     }
//     else
//     {
//         Serial.println("TOUCH -> WAKE");
//         lowPowerMode = false;
//         wakeRequested = true;
//         touchWakeArmed = false;
//     }
// }


// // ================================================================
// // LED BREATHING EFFECT
// // ================================================================

// void updateLedBreathing()
// {
//     if (lowPowerMode)
//     {
//         writeLed(0);
//         return;
//     }

//     unsigned long now = millis();
//     if (now - lastLedUpdate < LED_FADE_INTERVAL) return;
//     lastLedUpdate = now;

//     ledBrightness += ledFadeAmount;

//     if (ledBrightness >= 255)
//     {
//         ledBrightness = 255;
//         ledFadeAmount = -5;
//     }
//     else if (ledBrightness <= 0)
//     {
//         ledBrightness = 0;
//         ledFadeAmount = 5;
//     }

//     writeLed(ledBrightness);
// }


// // ================================================================
// // CHARGING STATUS LED BREATHING / SOLID (D3)
// // ================================================================

// void updateChargeLed()
// {
//     // nRF52840 ka hardware VBUS-detect register — batata hai ki
//     // charger/USB power abhi bhi physically connected hai ya nahi.
//     // CHG_STAT akela ye nahi bata sakta (Full-charge aur No-charger
//     // dono mein STAT = HIGH hi rehta hai), isliye VBUS check zaroori
//     // hai taaki charger nikalte hi LED turant OFF ho jaaye.
//     bool vbusPresent = (NRF_POWER->USBREGSTATUS & POWER_USBREGSTATUS_VBUSDETECT_Msk) != 0;

//     if (!vbusPresent)
//     {
//         // Charger nikla hua hai -> LED poori tarah OFF
//         chgLedBrightness = 0;
//         chgLedFadeAmount = 5;   // agli baar charging shuru ho to fade upar se hi start ho
//         writeChgLed(0);
//         return;
//     }

//     bool isCharging = (digitalRead(CHG_STAT_PIN) == LOW);   // Low = Charging

//     if (isCharging)
//     {
//         unsigned long now = millis();
//         if (now - lastChgLedUpdate < LED_FADE_INTERVAL) return;
//         lastChgLedUpdate = now;

//         chgLedBrightness += chgLedFadeAmount;

//         if (chgLedBrightness >= 255)
//         {
//             chgLedBrightness = 255;
//             chgLedFadeAmount = -5;
//         }
//         else if (chgLedBrightness <= 0)
//         {
//             chgLedBrightness = 0;
//             chgLedFadeAmount = 5;
//         }

//         writeChgLed(chgLedBrightness);
//     }
//     else
//     {
//         // VBUS hai lekin STAT = HIGH -> charging complete (Full) -> solid ON
//         chgLedBrightness = 255;
//         chgLedFadeAmount = -5;   // agli baar charging shuru ho to fade neeche se hi start ho
//         writeChgLed(255);
//     }
// }


// // ================================================================
// // ENTER / EXIT LOW POWER
// // ================================================================

// void enterLowPowerMode()
// {
//     Serial.println("================================");
//     Serial.println("ENTERING LOW POWER MODE");
//     Serial.println("================================");

//     if (bleSendTaskHandle != NULL) vTaskSuspend(bleSendTaskHandle);
//     if (audioQueue != NULL) xQueueReset(audioQueue);

//     stop_pdm();

//     writeLed(0);

//     Serial.println("PDM mic released.");
//     Serial.println("BLE remains active.");
//     Serial.println("SoftDevice automatic sleep will now take over.");

//     powerTransitionPending = false;
// }

// void exitLowPowerMode()
// {
//     Serial.println("================================");
//     Serial.println("EXITING LOW POWER MODE");
//     Serial.println("================================");

//     setup_pdm();

//     if (bleSendTaskHandle != NULL) vTaskResume(bleSendTaskHandle);

//     writeLed(0);
//     ledBrightness = 0;
//     ledFadeAmount = 5;

//     Serial.println("PDM mic restarted.");
//     Serial.println("Normal operation restored.");

//     wakeRequested = false;
// }


// // ================================================================
// // SETUP
// // ================================================================

// void setup()
// {
//     Serial.begin(115200);
//     delay(500);

//     Serial.println();
//     Serial.println("================================");
//     Serial.println("AURA PENDANT (XIAO nRF52840 Sense)");
//     Serial.println("BLE + PDM AUDIO + BATTERY");
//     Serial.println("APK LOW-POWER CONTROL");
//     Serial.println("================================");

//     // ------------------------------------------------------------
//     // LED
//     // ------------------------------------------------------------

//     pinMode(LED_PIN, OUTPUT);
//     writeLed(0);
//     ledBrightness = 0;
//     ledFadeAmount = 5;

//     // ------------------------------------------------------------
//     // CHARGING STATUS LED (D3)
//     // ------------------------------------------------------------

//     pinMode(CHG_LED_PIN, OUTPUT);
//     writeChgLed(0);

//     pinMode(CHG_STAT_PIN, INPUT);

//     pinMode(CHG_CTRL_PIN, OUTPUT);
//     digitalWrite(CHG_CTRL_PIN, HIGH);   // Fast Charge enable
//     Serial.println("Fast charging enabled (CHG_CTRL = HIGH).");

//     // ------------------------------------------------------------
//     // TOUCH
//     // ------------------------------------------------------------

//     configureTouchWakeup();
//     delay(1000);

//     // ------------------------------------------------------------
//     // ADC
//     // ------------------------------------------------------------

//     pinMode(VBAT_ENABLE, OUTPUT);
//     digitalWrite(VBAT_ENABLE, HIGH);   // start disabled
//     analogReadResolution(12);          // 0-4095, ESP32 code ke jaisa

//     // ------------------------------------------------------------
//     // RANDOM SEED (uECC RNG ke liye)
//     // ------------------------------------------------------------

//     randomSeed(analogRead(PIN_VBAT) ^ micros());
//     uECC_set_rng(&uecc_rng);

//     // ------------------------------------------------------------
//     // FAST PAIR KEY
//     // ------------------------------------------------------------

//       // One-time provisioning key block
    // uint8_t myKey[ANTISPOOF_PRIVKEY_LEN] = {0x73, 0xD5, 0x54, 0xC4, 0x58, 0x53, 0xCA, 0x3A, 0xCD, 0x42, 0x5B, 0x25, 0xA6, 0xF9, 0xF2, 0x7B, 0xF4, 0xAD, 0x22, 0x50, 0x0C, 0x55, 0x28, 0x76, 0x3F, 0xDA, 0x98, 0x87, 0xD1, 0xBB, 0x92, 0x56};
    // provision_fastpair_key(myKey, ANTISPOOF_PRIVKEY_LEN);


//     fastPairKeyLoaded = load_fastpair_key();

//     // ------------------------------------------------------------
//     // BATTERY FILTER INIT
//     // ------------------------------------------------------------

//     Serial.println("Initializing battery filter...");
//     for (int i = 0; i < FILTER_SAMPLES; i++)
//     {
//         getBatteryPercentage();
//         delay(10);
//     }

//     // ------------------------------------------------------------
//     // PDM MIC
//     // ------------------------------------------------------------

//     setup_pdm();

//     // ------------------------------------------------------------
//     // BLE
//     // ------------------------------------------------------------

//     setup_ble();

//     // ------------------------------------------------------------
//     // AUDIO QUEUE
//     // ------------------------------------------------------------

//     audioQueue = xQueueCreate(24, sizeof(AudioChunk));
//     if (audioQueue == NULL)
//     {
//         Serial.println("ERROR: Audio queue creation failed!");
//     }

//     // ------------------------------------------------------------
//     // BLE SEND TASK
//     // (PDM capture ka apna task nahi chahiye — onPDMdata() callback
//     //  hi seedha queue mein data daal deta hai)
//     // ------------------------------------------------------------

//     xTaskCreate(
//         bleSendTask,
//         "ble_send",
//         4096,
//         NULL,
//         1,
//         &bleSendTaskHandle
//     );

//     Serial.println();
//     Serial.println("================================");
//     Serial.println("LIVE STREAMING MODE READY");
//     Serial.println("APK / TOUCH POWER CONTROL:");
//     Serial.println("  SLEEP -> Low Power Mode");
//     Serial.println("  WAKE  -> Normal Mode");
//     Serial.println("  TOUCH -> Toggle Sleep/Wake");
//     Serial.println("================================");
// }


// // ================================================================
// // LOOP
// // ================================================================

// void loop()
// {
//     unsigned long currentMillis = millis();

//     handleTouchControl();
//     updateLedBreathing();
//     updateChargeLed();

//     // Connect hone ke turant baad (3 sec) MTU print kar do — battery
//     // cycle (10 sec) ka wait mat karo, taaki Serial Monitor mein
//     // turant dikh jaaye ki negotiation ho paayi ya nahi.
//     if (deviceConnected && !mtuDebugPrinted && (currentMillis - connectTimestamp > 3000))
//     {
//         BLEConnection* mtuConn = Bluefruit.Connection(activeConnHandle);
//         if (mtuConn != NULL)
//         {
//             Serial.println("================================");
//             Serial.printf("[DEBUG] Negotiated MTU after connect: %d bytes\n", mtuConn->getMtu());
//             Serial.println("================================");
//             mtuDebugPrinted = true;
//         }
//     }

//     if (lowPowerMode && powerTransitionPending)
//     {
//         enterLowPowerMode();
//     }

//     if (!lowPowerMode && wakeRequested)
//     {
//         exitLowPowerMode();
//     }

//     if (currentMillis - lastBatteryCheck >= BATTERY_INTERVAL)
//     {
//         lastBatteryCheck = currentMillis;

//         uint8_t batPercent = getBatteryPercentage();

//         if (deviceConnected)
//         {
//             blebas.write(batPercent);
//             blebas.notify(batPercent);
//             Serial.println("Battery level notified to client.");

//             BLEConnection* dbgConn = Bluefruit.Connection(activeConnHandle);
//             if (dbgConn != NULL)
//             {
//                 Serial.printf("[DEBUG] Current negotiated MTU: %d bytes\n", dbgConn->getMtu());
//             }
//         }
//     }

//     if (lowPowerMode)
//     {
//         // Manual light-sleep call ki zaroorat nahi — SoftDevice khud
//         // idle time mein CPU ko sleep karwa deta hai jab BLE stack
//         // ready hota hai. Hum sirf loop ko relax karte hain.
//         delay(100);
//         return;
//     }

//     delay(10);
// }































//////////////////////////Aura perfect working code ////////////////////////////////////////////////////////////////////











// #include <Arduino.h>
// #include <bluefruit.h>
// #include <PDM.h>

// #include <Adafruit_LittleFS.h>
// #include <InternalFileSystem.h>
// using namespace Adafruit_LittleFS_Namespace;

// #include <Crypto.h>
// #include <SHA256.h>
// #include <AES.h>
// #include <uECC.h>


// // ================================================================
// // CUSTOM BLE SERVICE (audio + text) — same UUIDs as original
// // ================================================================

// #define SERVICE_UUID   "12345678-1234-1234-1234-123456789abc"
// #define AUDIO_UUID     "12345678-1234-1234-1234-123456789abd"
// #define TEXT_UUID      "12345678-1234-1234-1234-123456789abe"

// BLEService        customService(SERVICE_UUID);
// BLECharacteristic pAudioCharacteristic(AUDIO_UUID);
// BLECharacteristic pTextCharacteristic(TEXT_UUID);

// volatile bool deviceConnected = false;
// volatile uint16_t activeConnHandle = BLE_CONN_HANDLE_INVALID;
// volatile unsigned long connectTimestamp = 0;
// volatile bool mtuDebugPrinted = false;


// // ================================================================
// // AUDIO
// // ================================================================

// #define AUDIO_CHUNK_PAYLOAD 90


// // ================================================================
// // BATTERY SERVICE (Adafruit's built-in Battery Service helper)
// // ================================================================

// BLEBas blebas;

// // XIAO nRF52840 (Sense) onboard battery-read pin + enable pin.
// // VBAT_ENABLE must be pulled LOW to close the resistor-divider
// // read circuit before analogRead(PIN_VBAT).
// #ifndef PIN_VBAT
// #define PIN_VBAT P0_31
// #endif
// #ifndef VBAT_ENABLE
// #define VBAT_ENABLE P0_14  // some cores name this P0_14 / VBAT_ENABLE
// #endif

// unsigned long lastBatteryCheck = 0;
// const unsigned long BATTERY_INTERVAL = 10000;


// // ================================================================
// // BATTERY FILTER
// // ================================================================

// #define FILTER_SAMPLES 30
// uint16_t adcSamplesHistory[FILTER_SAMPLES] = {0};
// int historyIndex = 0;
// bool historyFull = false;


// // ================================================================
// // GOOGLE FAST PAIR
// // ================================================================

// #define FASTPAIR_SERVICE_UUID_16   0xFE2C

// #define MODEL_ID_CHAR_UUID \
//         "FE2C1233-8366-4814-8EB0-01DE32100BEA"

// #define KEYBASED_PAIRING_CHAR_UUID \
//         "FE2C1234-8366-4814-8EB0-01DE32100BEA"

// #define PASSKEY_CHAR_UUID \
//         "FE2C1235-8366-4814-8EB0-01DE32100BEA"

// #define ACCOUNTKEY_CHAR_UUID \
//         "FE2C1236-8366-4814-8EB0-01DE32100BEA"

// const uint8_t MODEL_ID[3] = { 0x23, 0xD0, 0xBB };

// BLEService        fastPairService(FASTPAIR_SERVICE_UUID_16);
// BLECharacteristic pModelIdChar(MODEL_ID_CHAR_UUID);
// BLECharacteristic pKeyBasedPairingChar(KEYBASED_PAIRING_CHAR_UUID);
// BLECharacteristic pPasskeyChar(PASSKEY_CHAR_UUID);
// BLECharacteristic pAccountKeyChar(ACCOUNTKEY_CHAR_UUID);

// #define ANTISPOOF_PRIVKEY_LEN 32
// uint8_t antiSpoofingPrivateKey[ANTISPOOF_PRIVKEY_LEN];
// bool fastPairKeyLoaded = false;


// // ================================================================
// // PDM MICROPHONE (onboard MP34DT05, INMP441 ki jagah)
// // ================================================================

// #define SAMPLE_RATE   16000
// #define CHUNK_SIZE    512     // bytes (256 x int16 samples)

// struct AudioChunk
// {
//     uint8_t data[CHUNK_SIZE];
//     size_t len;
//     uint32_t captureUs;   
// };

// QueueHandle_t audioQueue = NULL;
// TaskHandle_t  bleSendTaskHandle = NULL;

// static int16_t pdmRawBuffer[CHUNK_SIZE / 2];
// volatile bool pdmRunning = false;


// // ================================================================
// // POWER MANAGEMENT
// // ================================================================

// volatile bool lowPowerMode = false;
// volatile bool powerTransitionPending = false;
// volatile bool wakeRequested = false;




// // ================================================================
// // TOUCH CONTROL
// // ================================================================

// #define TOUCH_PIN D1        // TTP223 OUT -> XIAO D1 se connect karein
// #define TOUCH_ACTIVE HIGH

// volatile bool touchWakeArmed = true;
// volatile bool touchControlEnabled = false;   
// unsigned long lastTouchEvent = 0;
// const unsigned long TOUCH_DEBOUNCE_MS = 300;


// // ================================================================
// // LED
// // ================================================================

// // XIAO nRF52840 Sense ka onboard LED (LED_BUILTIN) active-LOW hota hai.
// #define LED_PIN D2
// #define LED_ACTIVE_LOW false


// int ledBrightness = -10;
// int ledFadeAmount = 5;
// unsigned long lastLedUpdate = 0;
// const unsigned long LED_FADE_INTERVAL = 100;

// void writeLed(int brightness)
// {
//     int duty = LED_ACTIVE_LOW ? (255 - brightness) : brightness;
//     analogWrite(LED_PIN, duty);
// }


// // ================================================================
// // CHARGING STATUS LED (D3)
// // ================================================================
// #define CHG_LED_PIN   D3
// #define CHG_STAT_PIN  NRF_GPIO_PIN_MAP(0, 17)   // BQ25101 STAT: LOW = Charging, HIGH = Full/Idle
// #define CHG_CTRL_PIN  NRF_GPIO_PIN_MAP(0, 13)   // BQ25101 CHG_CTRL: HIGH = Fast Charge, LOW = Std Charge

// int chgLedBrightness = 0;
// int chgLedFadeAmount = 5;
// unsigned long lastChgLedUpdate = 0;

// void writeChgLed(int brightness)
// {
//     analogWrite(CHG_LED_PIN, brightness);
// }

// bool isVbusPresent()
// {

//     return (NRF_POWER->USBREGSTATUS & POWER_USBREGSTATUS_VBUSDETECT_Msk) != 0;
// }


// // ================================================================
// // FAST PAIR KEY STORAGE (InternalFS ki jagah ESP32 ke Preferences ki)
// // ================================================================

// void provision_fastpair_key(const uint8_t* key, size_t len)
// {
//     InternalFS.begin();

//     File file(InternalFS);
//     file.open("/fp_priv.bin", FILE_O_WRITE);
//     file.write(key, len);
//     file.close();

//     Serial.println("Fast Pair private key stored in InternalFS.");
// }

// bool load_fastpair_key()
// {
//     InternalFS.begin();

//     File file(InternalFS);
//     if (!file.open("/fp_priv.bin", FILE_O_READ))
//     {
//         Serial.println("WARNING: Fast Pair key not provisioned yet.");
//         return false;
//     }

//     int32_t n = file.read(antiSpoofingPrivateKey, ANTISPOOF_PRIVKEY_LEN);
//     file.close();

//     if (n != ANTISPOOF_PRIVKEY_LEN)
//     {
//         Serial.println("WARNING: Fast Pair key length mismatch.");
//         return false;
//     }

//     return true;
// }


// // ================================================================
// // CRYPTO - ECDH (micro-ecc, secp256r1) — mbedtls ecdh ki jagah
// // ================================================================

// static int uecc_rng(uint8_t* dest, unsigned size)
// {
//     for (unsigned i = 0; i < size; i++)
//     {
//         dest[i] = (uint8_t)random(0, 256);
//     }
//     return 1;
// }

// bool derive_shared_secret(
//     const uint8_t* peerPublicKey65,  // 0x04 || X(32) || Y(32) format
//     size_t peerPubLen,
//     uint8_t* sharedSecretOut,        // 32 bytes out
//     size_t* outLen
// )
// {
//     if (peerPubLen != 65 || peerPublicKey65[0] != 0x04)
//     {
//         Serial.println("ECDH: unexpected public key format");
//         return false;
//     }

//     // micro-ecc wants raw X||Y (64 bytes), no 0x04 prefix.
//     const uint8_t* rawXY = peerPublicKey65 + 1;

//     const struct uECC_Curve_t* curve = uECC_secp256r1();

//     int ok = uECC_shared_secret(
//         rawXY,
//         antiSpoofingPrivateKey,
//         sharedSecretOut,
//         curve
//     );

//     if (!ok)
//     {
//         Serial.println("ECDH: shared secret computation failed");
//         return false;
//     }

//     *outLen = 32;
//     return true;
// }


// // ================================================================
// // SHA256 (Crypto library)
// // ================================================================

// void sha256_hash(const uint8_t* data, size_t len, uint8_t out[32])
// {
//     SHA256 sha;
//     sha.reset();
//     sha.update(data, len);
//     sha.finalize(out, 32);
// }


// // ================================================================
// // AES ECB (Crypto library, AES128)
// // ================================================================

// void aes_ecb_decrypt(const uint8_t key[16], const uint8_t in[16], uint8_t out[16])
// {
//     AES128 aes;
//     aes.setKey(key, 16);
//     aes.decryptBlock(out, in);
// }

// void aes_ecb_encrypt(const uint8_t key[16], const uint8_t in[16], uint8_t out[16])
// {
//     AES128 aes;
//     aes.setKey(key, 16);
//     aes.encryptBlock(out, in);
// }


// // ================================================================
// // BATTERY
// // ================================================================

// volatile uint8_t lastBatteryPercent = 0;   
// static bool batteryFullLatched = false;    

// uint8_t getBatteryPercentage()
// {
//     digitalWrite(VBAT_ENABLE, LOW);   // divider circuit close karo
//     delayMicroseconds(200);

//     uint32_t currentSum = 0;
//     for (int i = 0; i < 15; i++)
//     {
//         currentSum += analogRead(PIN_VBAT);
//         delayMicroseconds(500);
//     }

//     uint16_t currentAverageSample = currentSum / 15;

//     adcSamplesHistory[historyIndex] = currentAverageSample;
//     historyIndex = (historyIndex + 1) % FILTER_SAMPLES;
//     if (historyIndex == 0) historyFull = true;

//     uint32_t totalHistorySum = 0;
//     int samplesCount = historyFull ? FILTER_SAMPLES : historyIndex;
//     if (samplesCount <= 0) samplesCount = 1;

//     for (int i = 0; i < samplesCount; i++)
//     {
//         totalHistorySum += adcSamplesHistory[i];
//     }

//     float rawValue = (float)totalHistorySum / samplesCount;


// const float ADC_REF_VOLTAGE = 3.6f;
// const float DIVIDER_RATIO   = 2.9608f;
// const float ADC_CALIBRATION = 1.022f;


//     float pinVoltage = ((rawValue * ADC_REF_VOLTAGE) / 4095.0f) * ADC_CALIBRATION;
//     float batteryVoltage = pinVoltage * DIVIDER_RATIO;

//     int percentage;

//     if (batteryVoltage >= 4.20f) percentage = 100;
//     else if (batteryVoltage >= 4.15f) percentage = 95 + (int)(((batteryVoltage - 4.15f) / 0.05f) * 5.0f);
//     else if (batteryVoltage >= 4.10f) percentage = 90 + (int)(((batteryVoltage - 4.10f) / 0.05f) * 5.0f);
//     else if (batteryVoltage >= 4.00f) percentage = 80 + (int)(((batteryVoltage - 4.00f) / 0.10f) * 10.0f);
//     else if (batteryVoltage >= 3.90f) percentage = 65 + (int)(((batteryVoltage - 3.90f) / 0.10f) * 15.0f);
//     else if (batteryVoltage >= 3.80f) percentage = 45 + (int)(((batteryVoltage - 3.80f) / 0.10f) * 20.0f);
//     else if (batteryVoltage >= 3.70f) percentage = 25 + (int)(((batteryVoltage - 3.70f) / 0.10f) * 20.0f);
//     else if (batteryVoltage >= 3.60f) percentage = 10 + (int)(((batteryVoltage - 3.60f) / 0.10f) * 15.0f);
//     else if (batteryVoltage >= 3.30f) percentage = (int)(((batteryVoltage - 3.30f) / 0.30f) * 10.0f);
//     else percentage = 0;

//     if (percentage > 100) percentage = 100;
//     if (percentage < 0) percentage = 0;

//     // Charger laga hone par ek baar 100% reach ho jaaye to usi charge
//     // session ke andar latch kar do — warna ADC/voltage noise ki wajah
//     // se 100% se 99%/98% par bounce karta rehta hai jabki charger
//     // abhi bhi laga hua hai. Charger nikalte hi latch reset ho jaata
//     // hai taaki agli baar sahi se fresh reading le.
//     bool vbusPresentNow = isVbusPresent();

//     if (!vbusPresentNow)
//     {
//         batteryFullLatched = false;
//     }
//     else if (percentage >= 100)
//     {
//         batteryFullLatched = true;
//     }

//     if (batteryFullLatched && vbusPresentNow)
//     {
//         percentage = 100;
//     }

//     digitalWrite(VBAT_ENABLE, HIGH);  // divider band karke leakage current bachao

//     Serial.printf(
//         "[BATTERY] Raw ADC: %.1f | Battery: %.2fV | %d%%\n",
//         rawValue, batteryVoltage, percentage
//     );

//     lastBatteryPercent = (uint8_t)percentage;

//     return (uint8_t)percentage;
// }


// // ================================================================
// // BLE CONNECT / DISCONNECT CALLBACKS
// // ================================================================

// void connect_callback(uint16_t conn_handle)
// {
//     deviceConnected = true;
//     activeConnHandle = conn_handle;
//     connectTimestamp = millis();
//     mtuDebugPrinted = false;
//     Serial.println("Client Connected");


//     BLEConnection* conn = Bluefruit.Connection(conn_handle);
//     if (conn != NULL)
//     {
//         conn->requestMtuExchange(247);
//         conn->requestDataLengthUpdate();
//         Serial.println("Requested MTU exchange (247) + data length update.");
//     }
// }

// void disconnect_callback(uint16_t conn_handle, uint8_t reason)
// {
//     deviceConnected = false;
//     activeConnHandle = BLE_CONN_HANDLE_INVALID;
//     Serial.println("Client Disconnected");

// }


// // ================================================================
// // TEXT / APK CALLBACK
// // ================================================================

// void text_write_callback(uint16_t conn_hdl, BLECharacteristic* chr, uint8_t* data, uint16_t len)
// {
//     if (len == 0) return;


//     char buf[65];
//     size_t copyLen = (len < sizeof(buf) - 1) ? len : (sizeof(buf) - 1);
//     memcpy(buf, data, copyLen);
//     buf[copyLen] = '\0';

//     String value(buf);
//     value.trim();

//     Serial.print("BLE command received: [");
//     Serial.print(value);
//     Serial.println("]");

//     if (value.equalsIgnoreCase("SLEEP"))
//     {
//         Serial.println("SLEEP command received.");
//         if (!lowPowerMode)
//         {
//             lowPowerMode = true;
//             powerTransitionPending = true;
//             Serial.println("Entering low-power mode...");
//         }
//         return;
//     }

//     if (value.equalsIgnoreCase("WAKE"))
//     {
//         Serial.println("WAKE command received.");
//         if (lowPowerMode)
//         {
//             lowPowerMode = false;
//             wakeRequested = true;
//             Serial.println("Leaving low-power mode...");
//         }
//         return;
//     }

//     if (value.equalsIgnoreCase("TOUCH_ON"))
//     {
//         touchControlEnabled = true;
//         Serial.println("Touch control ENABLED.");
//         return;
//     }

//     if (value.equalsIgnoreCase("TOUCH_OFF"))
//     {
//         touchControlEnabled = false;
//         Serial.println("Touch control DISABLED.");
//         return;
//     }

//     Serial.print("Transcription Update: ");
//     Serial.println(value.c_str());
// }


// // ================================================================
// // FAST PAIR - KEY BASED PAIRING
// // ================================================================

// void keybased_pairing_write_callback(uint16_t conn_hdl, BLECharacteristic* chr, uint8_t* data, uint16_t len)
// {
//     if (!fastPairKeyLoaded)
//     {
//         Serial.println("ERROR: Fast Pair key not loaded.");
//         return;
//     }

//     Serial.printf("KeyBasedPairing write received, %d bytes\n", len);

//     if (len < (16 + 65))
//     {
//         Serial.println("ERROR: Unexpected payload length.");
//         return;
//     }

//     const uint8_t* encryptedRequest = data;
//     const uint8_t* peerPublicKey = data + 16;
//     size_t peerPubLen = 65;

//     uint8_t sharedSecret[32];
//     size_t sharedLen = 0;

//     if (!derive_shared_secret(peerPublicKey, peerPubLen, sharedSecret, &sharedLen))
//     {
//         Serial.println("ERROR: ECDH failed.");
//         return;
//     }

//     uint8_t aesKey[32];
//     sha256_hash(sharedSecret, sharedLen, aesKey);

//     uint8_t decrypted[16];
//     aes_ecb_decrypt(aesKey, encryptedRequest, decrypted);

//     Serial.print("Decrypted request type byte: 0x");
//     Serial.println(decrypted[0], HEX);

//     uint8_t response[16] = {0};
//     response[0] = 0x01;

//     uint8_t encryptedResponse[16];
//     aes_ecb_encrypt(aesKey, response, encryptedResponse);

//     pKeyBasedPairingChar.notify(encryptedResponse, 16);

//     Serial.println("Key-based Pairing response sent.");
// }


// // ================================================================
// // FAST PAIR - PASSKEY
// // ================================================================

// void passkey_write_callback(uint16_t conn_hdl, BLECharacteristic* chr, uint8_t* data, uint16_t len)
// {
//     Serial.printf("Passkey characteristic write, %d bytes\n", len);
// }


// // ================================================================
// // FAST PAIR - ACCOUNT KEY
// // ================================================================

// void accountkey_write_callback(uint16_t conn_hdl, BLECharacteristic* chr, uint8_t* data, uint16_t len)
// {
//     if (len != 16)
//     {
//         Serial.println("ERROR: Unexpected Account Key length.");
//         return;
//     }

//     Serial.println("Account Key received, storing to InternalFS.");

//     InternalFS.begin();
//     File file(InternalFS);
//     file.open("/fp_account0.bin", FILE_O_WRITE);
//     file.write(data, 16);
//     file.close();
// }



// static uint8_t pdmStagingBuffer[CHUNK_SIZE];
// static size_t  pdmStagingLen = 0;

// void onPDMdata()
// {
//     int bytesAvailable = PDM.available();
//     if (bytesAvailable <= 0) return;

//     if (bytesAvailable > (int)sizeof(pdmRawBuffer))
//     {
//         bytesAvailable = sizeof(pdmRawBuffer);
//     }

//     PDM.read(pdmRawBuffer, bytesAvailable);

//     if (lowPowerMode || !pdmRunning)
//     {
//         pdmStagingLen = 0;   
//         return;
//     }

//     const uint8_t* src = (const uint8_t*)pdmRawBuffer;
//     size_t srcLen = (size_t)bytesAvailable;
//     size_t srcOffset = 0;

//     while (srcOffset < srcLen)
//     {
//         size_t spaceLeft = CHUNK_SIZE - pdmStagingLen;
//         size_t copyNow = (srcLen - srcOffset < spaceLeft)
//                          ? (srcLen - srcOffset)
//                          : spaceLeft;

//         memcpy(pdmStagingBuffer + pdmStagingLen, src + srcOffset, copyNow);
//         pdmStagingLen += copyNow;
//         srcOffset += copyNow;

//         if (pdmStagingLen == CHUNK_SIZE)
//         {
//             AudioChunk chunk;
//             chunk.len = CHUNK_SIZE;
//             chunk.captureUs = micros();   
//             memcpy(chunk.data, pdmStagingBuffer, CHUNK_SIZE);
//             pdmStagingLen = 0;

//             if (audioQueue != NULL)
//             {
                
//                 if (xQueueSend(audioQueue, &chunk, 0) != pdTRUE)
//                 {
                    
//                     AudioChunk discard;
//                     xQueueReceive(audioQueue, &discard, 0);
//                     xQueueSend(audioQueue, &chunk, 0);
//                 }
//             }
//         }
//     }
// }

// bool setup_pdm()
// {
//     Serial.println("Starting PDM mic...");

//     pdmStagingLen = 0; 

//     PDM.onReceive(onPDMdata);
//     PDM.setBufferSize(CHUNK_SIZE);

//     if (!PDM.begin(1, SAMPLE_RATE))   // mono, 16 kHz
//     {
//         Serial.println("PDM init failed!");
//         pdmRunning = false;
//         return false;
//     }

//     pdmRunning = true;
//     Serial.println("PDM mic started.");
//     return true;
// }

// void stop_pdm()
// {
//     if (!pdmRunning) return;

//     Serial.println("Stopping PDM mic for low power...");
//     PDM.end();
//     pdmRunning = false;
//     Serial.println("PDM mic stopped.");
// }


// // ================================================================
// // BLE SETUP
// // ================================================================

// void setup_ble()
// {
   
//     Bluefruit.configPrphBandwidth(BANDWIDTH_MAX);

//     Bluefruit.configPrphConn(
//         247,                                  // max MTU we'll support
//         BLE_GAP_EVENT_LENGTH_MIN,
//         20,                                   // bigger HVN notify queue (was: default ~5)
//         1                                     // max peripheral connections
//     );

   
//     Bluefruit.Periph.setConnInterval(6, 12); // 7.5ms - 15ms

   

//     Bluefruit.begin();
//     Bluefruit.autoConnLed(false);   // onboard blue LED ka auto blink/connect indicator band karo
//     Bluefruit.setTxPower(4);
//     Bluefruit.setName("Aura Pendant");

//     Bluefruit.Periph.setConnectCallback(connect_callback);
//     Bluefruit.Periph.setDisconnectCallback(disconnect_callback);

//     // ------------------------------------------------------------
//     // CUSTOM SERVICE
//     // ------------------------------------------------------------

//     customService.begin();

//     pAudioCharacteristic.setProperties(CHR_PROPS_NOTIFY);
//     pAudioCharacteristic.setPermission(SECMODE_OPEN, SECMODE_NO_ACCESS);
//     pAudioCharacteristic.setMaxLen(AUDIO_CHUNK_PAYLOAD);
//     pAudioCharacteristic.begin();

//     pTextCharacteristic.setProperties(CHR_PROPS_WRITE);
//     pTextCharacteristic.setPermission(SECMODE_NO_ACCESS, SECMODE_OPEN);
//     pTextCharacteristic.setMaxLen(64);
//     pTextCharacteristic.setWriteCallback(text_write_callback);
//     pTextCharacteristic.begin();

//     // ------------------------------------------------------------
//     // BATTERY SERVICE (Adafruit built-in helper — 0x180F/0x2A19)
//     // ------------------------------------------------------------

//     blebas.begin();
//     blebas.write(getBatteryPercentage());

//     // ------------------------------------------------------------
//     // FAST PAIR SERVICE
//     // ------------------------------------------------------------

//     fastPairService.begin();

//     pModelIdChar.setProperties(CHR_PROPS_READ);
//     pModelIdChar.setPermission(SECMODE_OPEN, SECMODE_NO_ACCESS);
//     pModelIdChar.setFixedLen(3);
//     pModelIdChar.begin();
//     pModelIdChar.write(MODEL_ID, 3);

//     pKeyBasedPairingChar.setProperties(CHR_PROPS_WRITE | CHR_PROPS_NOTIFY);
//     pKeyBasedPairingChar.setPermission(SECMODE_OPEN, SECMODE_OPEN);
//     pKeyBasedPairingChar.setMaxLen(81);
//     pKeyBasedPairingChar.setWriteCallback(keybased_pairing_write_callback);
//     pKeyBasedPairingChar.begin();

//     pPasskeyChar.setProperties(CHR_PROPS_WRITE | CHR_PROPS_NOTIFY);
//     pPasskeyChar.setPermission(SECMODE_OPEN, SECMODE_OPEN);
//     pPasskeyChar.setMaxLen(16);
//     pPasskeyChar.setWriteCallback(passkey_write_callback);
//     pPasskeyChar.begin();

//     pAccountKeyChar.setProperties(CHR_PROPS_WRITE);
//     pAccountKeyChar.setPermission(SECMODE_NO_ACCESS, SECMODE_OPEN);
//     pAccountKeyChar.setMaxLen(16);
//     pAccountKeyChar.setWriteCallback(accountkey_write_callback);
//     pAccountKeyChar.begin();

//     // ------------------------------------------------------------
//     // ADVERTISING
//     // ------------------------------------------------------------

//     Bluefruit.Advertising.addFlags(BLE_GAP_ADV_FLAGS_LE_ONLY_GENERAL_DISC_MODE);

//     // Fast Pair service-data: type 0x16, UUID16 (LE) + Model ID (3 bytes)
//     uint8_t fpAdvData[6];
//     fpAdvData[0] = (uint8_t)(FASTPAIR_SERVICE_UUID_16 & 0xFF);
//     fpAdvData[1] = (uint8_t)(FASTPAIR_SERVICE_UUID_16 >> 8);
//     fpAdvData[2] = MODEL_ID[0];
//     fpAdvData[3] = MODEL_ID[1];
//     fpAdvData[4] = MODEL_ID[2];
//     Bluefruit.Advertising.addData(BLE_GAP_AD_TYPE_SERVICE_DATA, fpAdvData, 5);

//     Bluefruit.Advertising.addTxPower();
//     Bluefruit.Advertising.addService(customService);

   
//     Bluefruit.ScanResponse.addName();

//     Bluefruit.Advertising.restartOnDisconnect(true);
//     Bluefruit.Advertising.setInterval(32, 244);
//     Bluefruit.Advertising.setFastTimeout(30);
//     Bluefruit.Advertising.start(0);

//     Serial.println("Advertising and Services loaded successfully.");
// }



// #define CHUNK_DURATION_MS  (uint32_t)((CHUNK_SIZE / 2) * 1000UL / SAMPLE_RATE)


// #define MIN_SANE_GAP_MS  8
// #define MAX_SANE_GAP_MS  40

// static uint32_t nextChunkDueMs = 0;
// static uint32_t lastCaptureUs = 0;
// static bool     haveLastCapture = false;

// void bleSendTask(void* pvParameters)
// {
//     AudioChunk chunk;

//     for (;;)
//     {
//         if (xQueueReceive(audioQueue, &chunk, pdMS_TO_TICKS(100)) == pdTRUE)
//         {
//             if (lowPowerMode) continue;
//             if (!deviceConnected) continue;

           
//             uint32_t gapMs = CHUNK_DURATION_MS;   // safe default

//             if (haveLastCapture)
//             {
//                 uint32_t gapUs = chunk.captureUs - lastCaptureUs;  // wraparound-safe (unsigned)
//                 uint32_t candidateMs = gapUs / 1000UL;

//                 if (candidateMs >= MIN_SANE_GAP_MS && candidateMs <= MAX_SANE_GAP_MS)
//                 {
//                     gapMs = candidateMs;
//                 }
               
//             }

//             lastCaptureUs = chunk.captureUs;
//             haveLastCapture = true;

//             uint32_t now = millis();

//             if (nextChunkDueMs == 0)
//             {
//                 nextChunkDueMs = now;   // pehla chunk turant bhejo
//             }

//             if (now < nextChunkDueMs)
//             {
//                 vTaskDelay(pdMS_TO_TICKS(nextChunkDueMs - now));
//             }
//             else if (now > nextChunkDueMs + 100)
//             {
                
//                 nextChunkDueMs = now;
//             }

//             // --------------------------------------------------------
          
//             size_t maxPayload = AUDIO_CHUNK_PAYLOAD;

//             BLEConnection* conn = Bluefruit.Connection(activeConnHandle);
//             if (conn != NULL)
//             {
//                 uint16_t mtu = conn->getMtu();
//                 size_t usable = (mtu > 3) ? (size_t)(mtu - 3) : 20;
//                 if (usable < maxPayload) maxPayload = usable;
//             }
//             else
//             {
//                 maxPayload = 20;   // safe fallback = default un-negotiated MTU
//             }

//             size_t offset = 0;

//             while (offset < chunk.len)
//             {
//                 if (!deviceConnected || lowPowerMode) break;

//                 size_t currentLen =
//                     (chunk.len - offset < maxPayload)
//                     ? (chunk.len - offset)
//                     : maxPayload;

//                 bool sent = pAudioCharacteristic.notify(chunk.data + offset, currentLen);

//                 if (!sent)
//                 {
                    
//                     vTaskDelay(pdMS_TO_TICKS(2));
//                     continue;
//                 }

//                 offset += currentLen;
//             }

          
//             nextChunkDueMs += gapMs;
//         }
//     }
// }


// // ================================================================
// // TOUCH SLEEP / WAKE
// // ================================================================

// void configureTouchWakeup()
// {
//     pinMode(TOUCH_PIN, INPUT);
//     Serial.println("Touch pin configured (D1). SoftDevice auto-wakes on GPIO activity.");
// }

// void handleTouchControl()
// {
//     if (!touchControlEnabled) return;   // APK se disable kiya hua hai -> touch bilkul ignore

//     bool touched = (digitalRead(TOUCH_PIN) == TOUCH_ACTIVE);
//     unsigned long now = millis();

//     if (!touchWakeArmed)
//     {
//         if (!touched)
//         {
//             touchWakeArmed = true;
//             Serial.println("Touch released. Wake touch armed.");
//         }
//         return;
//     }

//     if (!touched) return;
//     if (now - lastTouchEvent < TOUCH_DEBOUNCE_MS) return;

//     lastTouchEvent = now;

//     if (!lowPowerMode)
//     {
//         Serial.println("TOUCH -> SLEEP");
//         lowPowerMode = true;
//         powerTransitionPending = true;
//         touchWakeArmed = false;
//     }
//     else
//     {
//         Serial.println("TOUCH -> WAKE");
//         lowPowerMode = false;
//         wakeRequested = true;
//         touchWakeArmed = false;
//     }
// }


// // ================================================================
// // LED BREATHING EFFECT
// // ================================================================

// void updateLedBreathing()
// {
//     if (lowPowerMode)
//     {
//         writeLed(0);
//         return;
//     }

//     unsigned long now = millis();
//     if (now - lastLedUpdate < LED_FADE_INTERVAL) return;
//     lastLedUpdate = now;

//     ledBrightness += ledFadeAmount;

//     if (ledBrightness >= 255)
//     {
//         ledBrightness = 255;
//         ledFadeAmount = -5;
//     }
//     else if (ledBrightness <= 0)
//     {
//         ledBrightness = 0;
//         ledFadeAmount = 5;
//     }

//     writeLed(ledBrightness);
// }


// // ================================================================
// // CHARGING STATUS LED BREATHING / SOLID (D3)
// // ================================================================

// void updateChargeLed()
// {

//     bool vbusPresent = isVbusPresent();

//     if (!vbusPresent)
//     {
       
//         chgLedBrightness = 0;
//         chgLedFadeAmount = 5;   
//         writeChgLed(0);
//         return;
//     }

   
//     if (lastBatteryPercent >= 100)
//     {
//         chgLedBrightness = 255;
//         chgLedFadeAmount = -5;
//         writeChgLed(255);
//         return;
//     }

//     bool isCharging = (digitalRead(CHG_STAT_PIN) == LOW);   // Low = Charging

//     if (isCharging)
//     {
//         unsigned long now = millis();
//         if (now - lastChgLedUpdate < LED_FADE_INTERVAL) return;
//         lastChgLedUpdate = now;

//         chgLedBrightness += chgLedFadeAmount;

//         if (chgLedBrightness >= 255)
//         {
//             chgLedBrightness = 255;
//             chgLedFadeAmount = -5;
//         }
//         else if (chgLedBrightness <= 0)
//         {
//             chgLedBrightness = 0;
//             chgLedFadeAmount = 5;
//         }

//         writeChgLed(chgLedBrightness);
//     }
//     else
//     {
//         // VBUS  STAT = HIGH -> charging complete (Full) -> solid ON
//         chgLedBrightness = 255;
//         chgLedFadeAmount = -5;   
//         writeChgLed(255);
//     }
// }


// // ================================================================
// // ENTER / EXIT LOW POWER
// // ================================================================

// void enterLowPowerMode()
// {
//     Serial.println("================================");
//     Serial.println("ENTERING LOW POWER MODE");
//     Serial.println("================================");

//     if (bleSendTaskHandle != NULL) vTaskSuspend(bleSendTaskHandle);
//     if (audioQueue != NULL) xQueueReset(audioQueue);

//     stop_pdm();

//     writeLed(0);

//     Serial.println("PDM mic released.");
//     Serial.println("BLE remains active.");
//     Serial.println("SoftDevice automatic sleep will now take over.");

//     powerTransitionPending = false;
// }

// void exitLowPowerMode()
// {
//     Serial.println("================================");
//     Serial.println("EXITING LOW POWER MODE");
//     Serial.println("================================");

//     setup_pdm();

//     if (bleSendTaskHandle != NULL) vTaskResume(bleSendTaskHandle);

//     writeLed(0);
//     ledBrightness = 0;
//     ledFadeAmount = 5;

//     Serial.println("PDM mic restarted.");
//     Serial.println("Normal operation restored.");

//     wakeRequested = false;
// }


// // ================================================================
// // SETUP
// // ================================================================

// void setup()
// {
//     Serial.begin(115200);
//     delay(500);

//     Serial.println();
//     Serial.println("================================");
//     Serial.println("AURA PENDANT (XIAO nRF52840 Sense)");
//     Serial.println("BLE + PDM AUDIO + BATTERY");
//     Serial.println("APK LOW-POWER CONTROL");
//     Serial.println("================================");

//     // ------------------------------------------------------------
//     // LED
//     // ------------------------------------------------------------

//     pinMode(LED_PIN, OUTPUT);
//     writeLed(0);
//     ledBrightness = 0;
//     ledFadeAmount = 5;

//     // ------------------------------------------------------------
//     // CHARGING STATUS LED (D3)
//     // ------------------------------------------------------------

//     pinMode(CHG_LED_PIN, OUTPUT);
//     writeChgLed(0);

//     pinMode(CHG_STAT_PIN, INPUT);

//     pinMode(CHG_CTRL_PIN, OUTPUT);
//     digitalWrite(CHG_CTRL_PIN, HIGH);   // Fast Charge enable
//     Serial.println("Fast charging enabled (CHG_CTRL = HIGH).");

//     // ------------------------------------------------------------
//     // TOUCH
//     // ------------------------------------------------------------

//     configureTouchWakeup();
//     delay(1000);

//     // ------------------------------------------------------------
//     // ADC
//     // ------------------------------------------------------------

//     pinMode(VBAT_ENABLE, OUTPUT);
//     digitalWrite(VBAT_ENABLE, HIGH);   // start disabled
//     analogReadResolution(12);          // 0-4095, ESP32 code ke jaisa

//     // ------------------------------------------------------------
//     // RANDOM SEED (uECC RNG ke liye)
//     // ------------------------------------------------------------

//     randomSeed(analogRead(PIN_VBAT) ^ micros());
//     uECC_set_rng(&uecc_rng);

//     // ------------------------------------------------------------
//     // FAST PAIR KEY
//     // ------------------------------------------------------------


//     uint8_t myKey[ANTISPOOF_PRIVKEY_LEN] = {0x73, 0xD5, 0x54, 0xC4, 0x58, 0x53, 0xCA, 0x3A, 0xCD, 0x42, 0x5B, 0x25, 0xA6, 0xF9, 0xF2, 0x7B, 0xF4, 0xAD, 0x22, 0x50, 0x0C, 0x55, 0x28, 0x76, 0x3F, 0xDA, 0x98, 0x87, 0xD1, 0xBB, 0x92, 0x56};
//     provision_fastpair_key(myKey, ANTISPOOF_PRIVKEY_LEN);


//     fastPairKeyLoaded = load_fastpair_key();

//     // ------------------------------------------------------------
//     // BATTERY FILTER INIT
//     // ------------------------------------------------------------

//     Serial.println("Initializing battery filter...");
//     for (int i = 0; i < FILTER_SAMPLES; i++)
//     {
//         getBatteryPercentage();
//         delay(10);
//     }

//     // ------------------------------------------------------------
//     // PDM MIC
//     // ------------------------------------------------------------

//     setup_pdm();

//     // ------------------------------------------------------------
//     // BLE
//     // ------------------------------------------------------------

//     setup_ble();

//     // ------------------------------------------------------------
//     // AUDIO QUEUE
//     // ------------------------------------------------------------

//     audioQueue = xQueueCreate(24, sizeof(AudioChunk));
//     if (audioQueue == NULL)
//     {
//         Serial.println("ERROR: Audio queue creation failed!");
//     }

   
//     xTaskCreate(
//         bleSendTask,
//         "ble_send",
//         4096,
//         NULL,
//         1,
//         &bleSendTaskHandle
//     );

//     Serial.println();
//     Serial.println("================================");
//     Serial.println("LIVE STREAMING MODE READY");
//     Serial.println("APK / TOUCH POWER CONTROL:");
//     Serial.println("  SLEEP -> Low Power Mode");
//     Serial.println("  WAKE  -> Normal Mode");
//     Serial.println("  TOUCH -> Toggle Sleep/Wake");
//     Serial.println("================================");
// }


// // ================================================================
// // LOOP
// // ================================================================

// void loop()
// {
//     unsigned long currentMillis = millis();

//     handleTouchControl();
//     updateLedBreathing();
//     updateChargeLed();

    
//     if (deviceConnected && !mtuDebugPrinted && (currentMillis - connectTimestamp > 3000))
//     {
//         BLEConnection* mtuConn = Bluefruit.Connection(activeConnHandle);
//         if (mtuConn != NULL)
//         {
//             Serial.println("================================");
//             Serial.printf("[DEBUG] Negotiated MTU after connect: %d bytes\n", mtuConn->getMtu());
//             Serial.println("================================");
//             mtuDebugPrinted = true;
//         }
//     }

//     if (lowPowerMode && powerTransitionPending)
//     {
//         enterLowPowerMode();
//     }

//     if (!lowPowerMode && wakeRequested)
//     {
//         exitLowPowerMode();
//     }

//     if (currentMillis - lastBatteryCheck >= BATTERY_INTERVAL)
//     {
//         lastBatteryCheck = currentMillis;

//         uint8_t batPercent = getBatteryPercentage();

//         if (deviceConnected)
//         {
//             blebas.write(batPercent);
//             blebas.notify(batPercent);
//             Serial.println("Battery level notified to client.");

//             BLEConnection* dbgConn = Bluefruit.Connection(activeConnHandle);
//             if (dbgConn != NULL)
//             {
//                 Serial.printf("[DEBUG] Current negotiated MTU: %d bytes\n", dbgConn->getMtu());
//             }
//         }
//     }

//     if (lowPowerMode)
//     {
        
//         delay(100);
//         return;
//     }

//     delay(10);
// }
















#include <Arduino.h>
#include <bluefruit.h>
#include <PDM.h>

#include <Adafruit_LittleFS.h>
#include <InternalFileSystem.h>
using namespace Adafruit_LittleFS_Namespace;

#include <Crypto.h>
#include <SHA256.h>
#include <AES.h>
#include <uECC.h>


// ================================================================
// CUSTOM BLE SERVICE (audio + text) — same UUIDs as original
// ================================================================

#define SERVICE_UUID   "12345678-1234-1234-1234-123456789abc"
#define AUDIO_UUID     "12345678-1234-1234-1234-123456789abd"
#define TEXT_UUID      "12345678-1234-1234-1234-123456789abe"

BLEService        customService(SERVICE_UUID);
BLECharacteristic pAudioCharacteristic(AUDIO_UUID);
BLECharacteristic pTextCharacteristic(TEXT_UUID);

volatile bool deviceConnected = false;
volatile uint16_t activeConnHandle = BLE_CONN_HANDLE_INVALID;
volatile unsigned long connectTimestamp = 0;
volatile bool mtuDebugPrinted = false;


// ================================================================
// AUDIO
// ================================================================

#define AUDIO_CHUNK_PAYLOAD 90


// ================================================================
// BATTERY SERVICE (Adafruit's built-in Battery Service helper)
// ================================================================

BLEBas blebas;

// XIAO nRF52840 (Sense) onboard battery-read pin + enable pin.
// VBAT_ENABLE must be pulled LOW to close the resistor-divider
// read circuit before analogRead(PIN_VBAT).
#ifndef PIN_VBAT
#define PIN_VBAT P0_31
#endif
#ifndef VBAT_ENABLE
#define VBAT_ENABLE P0_14  // some cores name this P0_14 / VBAT_ENABLE
#endif

unsigned long lastBatteryCheck = 0;
const unsigned long BATTERY_INTERVAL = 10000;


// ================================================================
// BATTERY FILTER
// ================================================================

#define FILTER_SAMPLES 30
uint16_t adcSamplesHistory[FILTER_SAMPLES] = {0};
int historyIndex = 0;
bool historyFull = false;


// ================================================================
// GOOGLE FAST PAIR
// ================================================================

#define FASTPAIR_SERVICE_UUID_16   0xFE2C

#define MODEL_ID_CHAR_UUID \
        "FE2C1233-8366-4814-8EB0-01DE32100BEA"

#define KEYBASED_PAIRING_CHAR_UUID \
        "FE2C1234-8366-4814-8EB0-01DE32100BEA"

#define PASSKEY_CHAR_UUID \
        "FE2C1235-8366-4814-8EB0-01DE32100BEA"

#define ACCOUNTKEY_CHAR_UUID \
        "FE2C1236-8366-4814-8EB0-01DE32100BEA"

const uint8_t MODEL_ID[3] = { 0x23, 0xD0, 0xBB };

BLEService        fastPairService(FASTPAIR_SERVICE_UUID_16);
BLECharacteristic pModelIdChar(MODEL_ID_CHAR_UUID);
BLECharacteristic pKeyBasedPairingChar(KEYBASED_PAIRING_CHAR_UUID);
BLECharacteristic pPasskeyChar(PASSKEY_CHAR_UUID);
BLECharacteristic pAccountKeyChar(ACCOUNTKEY_CHAR_UUID);

#define ANTISPOOF_PRIVKEY_LEN 32
uint8_t antiSpoofingPrivateKey[ANTISPOOF_PRIVKEY_LEN];
bool fastPairKeyLoaded = false;


// ================================================================
// PDM MICROPHONE (onboard MP34DT05, INMP441 ki jagah)
// ================================================================

#define SAMPLE_RATE   16000
#define CHUNK_SIZE    512     // bytes (256 x int16 samples)

struct AudioChunk
{
    uint8_t data[CHUNK_SIZE];
    size_t len;
    uint32_t captureUs;   
};

QueueHandle_t audioQueue = NULL;
TaskHandle_t  bleSendTaskHandle = NULL;

static int16_t pdmRawBuffer[CHUNK_SIZE / 2];
volatile bool pdmRunning = false;


// ================================================================
// POWER MANAGEMENT
// ================================================================

volatile bool lowPowerMode = false;
volatile bool powerTransitionPending = false;
volatile bool wakeRequested = false;




// ================================================================
// TOUCH CONTROL
// ================================================================

#define TOUCH_PIN D1        // TTP223 OUT -> XIAO D1 se connect karein
#define TOUCH_ACTIVE HIGH

volatile bool touchWakeArmed = true;
volatile bool touchControlEnabled = false;   
unsigned long lastTouchEvent = 0;
const unsigned long TOUCH_DEBOUNCE_MS = 300;

// ---- DOUBLE TAP DETECTION (naya) ----
#define DOUBLE_TAP_WINDOW_MS    600   // dono taps ke beech max gap
#define TAP_DEBOUNCE_MS         80    // ek hi tap ke glitch ignore
#define DOUBLE_TAP_COOLDOWN_MS  800   // toggle ke baad itni der naye taps ignore

volatile uint8_t       tapCount = 0;
volatile unsigned long firstTapMs = 0;
volatile unsigned long lastTapMs = 0;
volatile unsigned long lastDoubleTapMs = 0;
volatile bool          doubleTapDetected = false;


// ================================================================
// LED
// ================================================================

// XIAO nRF52840 Sense ka onboard LED (LED_BUILTIN) active-LOW hota hai.
#define LED_PIN D2
#define LED_ACTIVE_LOW false


int ledBrightness = -10;
int ledFadeAmount = 5;
unsigned long lastLedUpdate = 0;
const unsigned long LED_FADE_INTERVAL = 100;

void writeLed(int brightness)
{
    int duty = LED_ACTIVE_LOW ? (255 - brightness) : brightness;
    analogWrite(LED_PIN, duty);
}


// ================================================================
// CHARGING STATUS LED (D3)
// ================================================================
#define CHG_LED_PIN   D3
#define CHG_STAT_PIN  NRF_GPIO_PIN_MAP(0, 17)   // BQ25101 STAT: LOW = Charging, HIGH = Full/Idle
#define CHG_CTRL_PIN  NRF_GPIO_PIN_MAP(0, 13)   // BQ25101 CHG_CTRL: HIGH = Fast Charge, LOW = Std Charge

int chgLedBrightness = 0;
int chgLedFadeAmount = 5;
unsigned long lastChgLedUpdate = 0;

void writeChgLed(int brightness)
{
    analogWrite(CHG_LED_PIN, brightness);
}

bool isVbusPresent()
{

    return (NRF_POWER->USBREGSTATUS & POWER_USBREGSTATUS_VBUSDETECT_Msk) != 0;
}






// ================================================================
// CHARGER LAGNE PAR AUTO SLEEP
// ================================================================

#define CHARGER_DEBOUNCE_MS  500   // charger state itni der stable rahe tabhi maano

void handleChargerSleep()
{
    static bool chargerState  = false;   // last confirmed charger state
    static bool changePending = false;
    static unsigned long changeStartMs = 0;

    bool vbusNow = isVbusPresent();
    unsigned long now = millis();

    // State same hai -> kuch nahi karna
    if (vbusNow == chargerState)
    {
        changePending = false;
        return;
    }

    // State badli -> thodi der stable rehne do (connector ka jhatka ignore)
    if (!changePending)
    {
        changePending = true;
        changeStartMs = now;
        return;
    }
    if (now - changeStartMs < CHARGER_DEBOUNCE_MS) return;

    changePending = false;
    chargerState = vbusNow;

    if (chargerState)
    {
        // ---- CHARGER LAGA -> SLEEP ----
        Serial.println("CHARGER CONNECTED -> SLEEP");
        if (!lowPowerMode)
        {
            lowPowerMode = true;
            powerTransitionPending = true;
        }
    }
    else
    {
        // ---- CHARGER HATA -> sleep mein hi raho, double tap ka wait ----
        Serial.println("CHARGER REMOVED -> double tap to wake");
    }
}



// ================================================================
// FAST PAIR KEY STORAGE (InternalFS ki jagah ESP32 ke Preferences ki)
// ================================================================

void provision_fastpair_key(const uint8_t* key, size_t len)
{
    InternalFS.begin();

    File file(InternalFS);
    file.open("/fp_priv.bin", FILE_O_WRITE);
    file.write(key, len);
    file.close();

    Serial.println("Fast Pair private key stored in InternalFS.");
}

bool load_fastpair_key()
{
    InternalFS.begin();

    File file(InternalFS);
    if (!file.open("/fp_priv.bin", FILE_O_READ))
    {
        Serial.println("WARNING: Fast Pair key not provisioned yet.");
        return false;
    }

    int32_t n = file.read(antiSpoofingPrivateKey, ANTISPOOF_PRIVKEY_LEN);
    file.close();

    if (n != ANTISPOOF_PRIVKEY_LEN)
    {
        Serial.println("WARNING: Fast Pair key length mismatch.");
        return false;
    }

    return true;
}


// ================================================================
// CRYPTO - ECDH (micro-ecc, secp256r1) — mbedtls ecdh ki jagah
// ================================================================

static int uecc_rng(uint8_t* dest, unsigned size)
{
    for (unsigned i = 0; i < size; i++)
    {
        dest[i] = (uint8_t)random(0, 256);
    }
    return 1;
}

bool derive_shared_secret(
    const uint8_t* peerPublicKey65,  // 0x04 || X(32) || Y(32) format
    size_t peerPubLen,
    uint8_t* sharedSecretOut,        // 32 bytes out
    size_t* outLen
)
{
    if (peerPubLen != 65 || peerPublicKey65[0] != 0x04)
    {
        Serial.println("ECDH: unexpected public key format");
        return false;
    }

    // micro-ecc wants raw X||Y (64 bytes), no 0x04 prefix.
    const uint8_t* rawXY = peerPublicKey65 + 1;

    const struct uECC_Curve_t* curve = uECC_secp256r1();

    int ok = uECC_shared_secret(
        rawXY,
        antiSpoofingPrivateKey,
        sharedSecretOut,
        curve
    );

    if (!ok)
    {
        Serial.println("ECDH: shared secret computation failed");
        return false;
    }

    *outLen = 32;
    return true;
}


// ================================================================
// SHA256 (Crypto library)
// ================================================================

void sha256_hash(const uint8_t* data, size_t len, uint8_t out[32])
{
    SHA256 sha;
    sha.reset();
    sha.update(data, len);
    sha.finalize(out, 32);
}


// ================================================================
// AES ECB (Crypto library, AES128)
// ================================================================

void aes_ecb_decrypt(const uint8_t key[16], const uint8_t in[16], uint8_t out[16])
{
    AES128 aes;
    aes.setKey(key, 16);
    aes.decryptBlock(out, in);
}

void aes_ecb_encrypt(const uint8_t key[16], const uint8_t in[16], uint8_t out[16])
{
    AES128 aes;
    aes.setKey(key, 16);
    aes.encryptBlock(out, in);
}


// ================================================================
// BATTERY
// ================================================================

volatile uint8_t lastBatteryPercent = 0;   
static bool batteryFullLatched = false;    

uint8_t getBatteryPercentage()
{
    digitalWrite(VBAT_ENABLE, LOW);   // divider circuit close karo
    delayMicroseconds(200);

    uint32_t currentSum = 0;
    for (int i = 0; i < 15; i++)
    {
        currentSum += analogRead(PIN_VBAT);
        delayMicroseconds(500);
    }

    uint16_t currentAverageSample = currentSum / 15;

    adcSamplesHistory[historyIndex] = currentAverageSample;
    historyIndex = (historyIndex + 1) % FILTER_SAMPLES;
    if (historyIndex == 0) historyFull = true;

    uint32_t totalHistorySum = 0;
    int samplesCount = historyFull ? FILTER_SAMPLES : historyIndex;
    if (samplesCount <= 0) samplesCount = 1;

    for (int i = 0; i < samplesCount; i++)
    {
        totalHistorySum += adcSamplesHistory[i];
    }

    float rawValue = (float)totalHistorySum / samplesCount;


const float ADC_REF_VOLTAGE = 3.6f;
const float DIVIDER_RATIO   = 2.9608f;
const float ADC_CALIBRATION = 1.022f;


    float pinVoltage = ((rawValue * ADC_REF_VOLTAGE) / 4095.0f) * ADC_CALIBRATION;
    float batteryVoltage = pinVoltage * DIVIDER_RATIO;

    int percentage;

    if (batteryVoltage >= 4.20f) percentage = 100;
    else if (batteryVoltage >= 4.15f) percentage = 95 + (int)(((batteryVoltage - 4.15f) / 0.05f) * 5.0f);
    else if (batteryVoltage >= 4.10f) percentage = 90 + (int)(((batteryVoltage - 4.10f) / 0.05f) * 5.0f);
    else if (batteryVoltage >= 4.00f) percentage = 80 + (int)(((batteryVoltage - 4.00f) / 0.10f) * 10.0f);
    else if (batteryVoltage >= 3.90f) percentage = 65 + (int)(((batteryVoltage - 3.90f) / 0.10f) * 15.0f);
    else if (batteryVoltage >= 3.80f) percentage = 45 + (int)(((batteryVoltage - 3.80f) / 0.10f) * 20.0f);
    else if (batteryVoltage >= 3.70f) percentage = 25 + (int)(((batteryVoltage - 3.70f) / 0.10f) * 20.0f);
    else if (batteryVoltage >= 3.60f) percentage = 10 + (int)(((batteryVoltage - 3.60f) / 0.10f) * 15.0f);
    else if (batteryVoltage >= 3.30f) percentage = (int)(((batteryVoltage - 3.30f) / 0.30f) * 10.0f);
    else percentage = 0;

    if (percentage > 100) percentage = 100;
    if (percentage < 0) percentage = 0;

    // Charger laga hone par ek baar 100% reach ho jaaye to usi charge
    // session ke andar latch kar do — warna ADC/voltage noise ki wajah
    // se 100% se 99%/98% par bounce karta rehta hai jabki charger
    // abhi bhi laga hua hai. Charger nikalte hi latch reset ho jaata
    // hai taaki agli baar sahi se fresh reading le.
    bool vbusPresentNow = isVbusPresent();

    if (!vbusPresentNow)
    {
        batteryFullLatched = false;
    }
    else if (percentage >= 100)
    {
        batteryFullLatched = true;
    }

    if (batteryFullLatched && vbusPresentNow)
    {
        percentage = 100;
    }

    digitalWrite(VBAT_ENABLE, HIGH);  // divider band karke leakage current bachao

    Serial.printf(
        "[BATTERY] Raw ADC: %.1f | Battery: %.2fV | %d%%\n",
        rawValue, batteryVoltage, percentage
    );

    lastBatteryPercent = (uint8_t)percentage;

    return (uint8_t)percentage;
}


// ================================================================
// BLE CONNECT / DISCONNECT CALLBACKS
// ================================================================

void connect_callback(uint16_t conn_handle)
{
    deviceConnected = true;
    activeConnHandle = conn_handle;
    connectTimestamp = millis();
    mtuDebugPrinted = false;
    Serial.println("Client Connected");


    BLEConnection* conn = Bluefruit.Connection(conn_handle);
    if (conn != NULL)
    {
        conn->requestMtuExchange(247);
        conn->requestDataLengthUpdate();
        Serial.println("Requested MTU exchange (247) + data length update.");
    }
}

void disconnect_callback(uint16_t conn_handle, uint8_t reason)
{
    deviceConnected = false;
    activeConnHandle = BLE_CONN_HANDLE_INVALID;
    Serial.println("Client Disconnected");

}


// ================================================================
// TEXT / APK CALLBACK
// ================================================================

void text_write_callback(uint16_t conn_hdl, BLECharacteristic* chr, uint8_t* data, uint16_t len)
{
    if (len == 0) return;


    char buf[65];
    size_t copyLen = (len < sizeof(buf) - 1) ? len : (sizeof(buf) - 1);
    memcpy(buf, data, copyLen);
    buf[copyLen] = '\0';

    String value(buf);
    value.trim();

    Serial.print("BLE command received: [");
    Serial.print(value);
    Serial.println("]");

    if (value.equalsIgnoreCase("SLEEP"))
    {
        Serial.println("SLEEP command received.");
        if (!lowPowerMode)
        {
            lowPowerMode = true;
            powerTransitionPending = true;
            Serial.println("Entering low-power mode...");
        }
        return;
    }

    if (value.equalsIgnoreCase("WAKE"))
    {
        Serial.println("WAKE command received.");
        if (lowPowerMode)
        {
            lowPowerMode = false;
            wakeRequested = true;
            Serial.println("Leaving low-power mode...");
        }
        return;
    }

    if (value.equalsIgnoreCase("TOUCH_ON"))
    {
        touchControlEnabled = true;
        Serial.println("Touch control ENABLED.");
        return;
    }

    if (value.equalsIgnoreCase("TOUCH_OFF"))
    {
        touchControlEnabled = false;
        Serial.println("Touch control DISABLED.");
        return;
    }

    Serial.print("Transcription Update: ");
    Serial.println(value.c_str());
}


// ================================================================
// FAST PAIR - KEY BASED PAIRING
// ================================================================

void keybased_pairing_write_callback(uint16_t conn_hdl, BLECharacteristic* chr, uint8_t* data, uint16_t len)
{
    if (!fastPairKeyLoaded)
    {
        Serial.println("ERROR: Fast Pair key not loaded.");
        return;
    }

    Serial.printf("KeyBasedPairing write received, %d bytes\n", len);

    if (len < (16 + 65))
    {
        Serial.println("ERROR: Unexpected payload length.");
        return;
    }

    const uint8_t* encryptedRequest = data;
    const uint8_t* peerPublicKey = data + 16;
    size_t peerPubLen = 65;

    uint8_t sharedSecret[32];
    size_t sharedLen = 0;

    if (!derive_shared_secret(peerPublicKey, peerPubLen, sharedSecret, &sharedLen))
    {
        Serial.println("ERROR: ECDH failed.");
        return;
    }

    uint8_t aesKey[32];
    sha256_hash(sharedSecret, sharedLen, aesKey);

    uint8_t decrypted[16];
    aes_ecb_decrypt(aesKey, encryptedRequest, decrypted);

    Serial.print("Decrypted request type byte: 0x");
    Serial.println(decrypted[0], HEX);

    uint8_t response[16] = {0};
    response[0] = 0x01;

    uint8_t encryptedResponse[16];
    aes_ecb_encrypt(aesKey, response, encryptedResponse);

    pKeyBasedPairingChar.notify(encryptedResponse, 16);

    Serial.println("Key-based Pairing response sent.");
}


// ================================================================
// FAST PAIR - PASSKEY
// ================================================================

void passkey_write_callback(uint16_t conn_hdl, BLECharacteristic* chr, uint8_t* data, uint16_t len)
{
    Serial.printf("Passkey characteristic write, %d bytes\n", len);
}


// ================================================================
// FAST PAIR - ACCOUNT KEY
// ================================================================

void accountkey_write_callback(uint16_t conn_hdl, BLECharacteristic* chr, uint8_t* data, uint16_t len)
{
    if (len != 16)
    {
        Serial.println("ERROR: Unexpected Account Key length.");
        return;
    }

    Serial.println("Account Key received, storing to InternalFS.");

    InternalFS.begin();
    File file(InternalFS);
    file.open("/fp_account0.bin", FILE_O_WRITE);
    file.write(data, 16);
    file.close();
}



static uint8_t pdmStagingBuffer[CHUNK_SIZE];
static size_t  pdmStagingLen = 0;

void onPDMdata()
{
    int bytesAvailable = PDM.available();
    if (bytesAvailable <= 0) return;

    if (bytesAvailable > (int)sizeof(pdmRawBuffer))
    {
        bytesAvailable = sizeof(pdmRawBuffer);
    }

    PDM.read(pdmRawBuffer, bytesAvailable);

    if (lowPowerMode || !pdmRunning)
    {
        pdmStagingLen = 0;   
        return;
    }

    const uint8_t* src = (const uint8_t*)pdmRawBuffer;
    size_t srcLen = (size_t)bytesAvailable;
    size_t srcOffset = 0;

    while (srcOffset < srcLen)
    {
        size_t spaceLeft = CHUNK_SIZE - pdmStagingLen;
        size_t copyNow = (srcLen - srcOffset < spaceLeft)
                         ? (srcLen - srcOffset)
                         : spaceLeft;

        memcpy(pdmStagingBuffer + pdmStagingLen, src + srcOffset, copyNow);
        pdmStagingLen += copyNow;
        srcOffset += copyNow;

        if (pdmStagingLen == CHUNK_SIZE)
        {
            AudioChunk chunk;
            chunk.len = CHUNK_SIZE;
            chunk.captureUs = micros();   
            memcpy(chunk.data, pdmStagingBuffer, CHUNK_SIZE);
            pdmStagingLen = 0;

            if (audioQueue != NULL)
            {
                
                if (xQueueSend(audioQueue, &chunk, 0) != pdTRUE)
                {
                    
                    AudioChunk discard;
                    xQueueReceive(audioQueue, &discard, 0);
                    xQueueSend(audioQueue, &chunk, 0);
                }
            }
        }
    }
}

bool setup_pdm()
{
    Serial.println("Starting PDM mic...");

    pdmStagingLen = 0; 

    PDM.onReceive(onPDMdata);
    PDM.setBufferSize(CHUNK_SIZE);

    if (!PDM.begin(1, SAMPLE_RATE))   // mono, 16 kHz
    {
        Serial.println("PDM init failed!");
        pdmRunning = false;
        return false;
    }

    pdmRunning = true;
    Serial.println("PDM mic started.");
    return true;
}

void stop_pdm()
{
    if (!pdmRunning) return;

    Serial.println("Stopping PDM mic for low power...");
    PDM.end();
    pdmRunning = false;
    Serial.println("PDM mic stopped.");
}


// ================================================================
// BLE SETUP
// ================================================================

void setup_ble()
{
   
    Bluefruit.configPrphBandwidth(BANDWIDTH_MAX);

    Bluefruit.configPrphConn(
        247,                                  // max MTU we'll support
        BLE_GAP_EVENT_LENGTH_MIN,
        20,                                   // bigger HVN notify queue (was: default ~5)
        1                                     // max peripheral connections
    );

   
    Bluefruit.Periph.setConnInterval(6, 12); // 7.5ms - 15ms

   

    Bluefruit.begin();
    Bluefruit.autoConnLed(false);   // onboard blue LED ka auto blink/connect indicator band karo
    Bluefruit.setTxPower(4);
    Bluefruit.setName("Aura Pendant");

    Bluefruit.Periph.setConnectCallback(connect_callback);
    Bluefruit.Periph.setDisconnectCallback(disconnect_callback);

    // ------------------------------------------------------------
    // CUSTOM SERVICE
    // ------------------------------------------------------------

    customService.begin();

    pAudioCharacteristic.setProperties(CHR_PROPS_NOTIFY);
    pAudioCharacteristic.setPermission(SECMODE_OPEN, SECMODE_NO_ACCESS);
    pAudioCharacteristic.setMaxLen(AUDIO_CHUNK_PAYLOAD);
    pAudioCharacteristic.begin();

    pTextCharacteristic.setProperties(CHR_PROPS_WRITE);
    pTextCharacteristic.setPermission(SECMODE_NO_ACCESS, SECMODE_OPEN);
    pTextCharacteristic.setMaxLen(64);
    pTextCharacteristic.setWriteCallback(text_write_callback);
    pTextCharacteristic.begin();

    // ------------------------------------------------------------
    // BATTERY SERVICE (Adafruit built-in helper — 0x180F/0x2A19)
    // ------------------------------------------------------------

    blebas.begin();
    blebas.write(getBatteryPercentage());

    // ------------------------------------------------------------
    // FAST PAIR SERVICE
    // ------------------------------------------------------------

    fastPairService.begin();

    pModelIdChar.setProperties(CHR_PROPS_READ);
    pModelIdChar.setPermission(SECMODE_OPEN, SECMODE_NO_ACCESS);
    pModelIdChar.setFixedLen(3);
    pModelIdChar.begin();
    pModelIdChar.write(MODEL_ID, 3);

    pKeyBasedPairingChar.setProperties(CHR_PROPS_WRITE | CHR_PROPS_NOTIFY);
    pKeyBasedPairingChar.setPermission(SECMODE_OPEN, SECMODE_OPEN);
    pKeyBasedPairingChar.setMaxLen(81);
    pKeyBasedPairingChar.setWriteCallback(keybased_pairing_write_callback);
    pKeyBasedPairingChar.begin();

    pPasskeyChar.setProperties(CHR_PROPS_WRITE | CHR_PROPS_NOTIFY);
    pPasskeyChar.setPermission(SECMODE_OPEN, SECMODE_OPEN);
    pPasskeyChar.setMaxLen(16);
    pPasskeyChar.setWriteCallback(passkey_write_callback);
    pPasskeyChar.begin();

    pAccountKeyChar.setProperties(CHR_PROPS_WRITE);
    pAccountKeyChar.setPermission(SECMODE_NO_ACCESS, SECMODE_OPEN);
    pAccountKeyChar.setMaxLen(16);
    pAccountKeyChar.setWriteCallback(accountkey_write_callback);
    pAccountKeyChar.begin();

    // ------------------------------------------------------------
    // ADVERTISING
    // ------------------------------------------------------------

    Bluefruit.Advertising.addFlags(BLE_GAP_ADV_FLAGS_LE_ONLY_GENERAL_DISC_MODE);

    // Fast Pair service-data: type 0x16, UUID16 (LE) + Model ID (3 bytes)
    uint8_t fpAdvData[6];
    fpAdvData[0] = (uint8_t)(FASTPAIR_SERVICE_UUID_16 & 0xFF);
    fpAdvData[1] = (uint8_t)(FASTPAIR_SERVICE_UUID_16 >> 8);
    fpAdvData[2] = MODEL_ID[0];
    fpAdvData[3] = MODEL_ID[1];
    fpAdvData[4] = MODEL_ID[2];
    Bluefruit.Advertising.addData(BLE_GAP_AD_TYPE_SERVICE_DATA, fpAdvData, 5);

    Bluefruit.Advertising.addTxPower();
    Bluefruit.Advertising.addService(customService);

   
    Bluefruit.ScanResponse.addName();

    Bluefruit.Advertising.restartOnDisconnect(true);
    Bluefruit.Advertising.setInterval(32, 244);
    Bluefruit.Advertising.setFastTimeout(30);
    Bluefruit.Advertising.start(0);

    Serial.println("Advertising and Services loaded successfully.");
}



#define CHUNK_DURATION_MS  (uint32_t)((CHUNK_SIZE / 2) * 1000UL / SAMPLE_RATE)


#define MIN_SANE_GAP_MS  8
#define MAX_SANE_GAP_MS  40

static uint32_t nextChunkDueMs = 0;
static uint32_t lastCaptureUs = 0;
static bool     haveLastCapture = false;

void bleSendTask(void* pvParameters)
{
    AudioChunk chunk;

    for (;;)
    {
        if (xQueueReceive(audioQueue, &chunk, pdMS_TO_TICKS(100)) == pdTRUE)
        {
            if (lowPowerMode) continue;
            if (!deviceConnected) continue;

           
            uint32_t gapMs = CHUNK_DURATION_MS;   // safe default

            if (haveLastCapture)
            {
                uint32_t gapUs = chunk.captureUs - lastCaptureUs;  // wraparound-safe (unsigned)
                uint32_t candidateMs = gapUs / 1000UL;

                if (candidateMs >= MIN_SANE_GAP_MS && candidateMs <= MAX_SANE_GAP_MS)
                {
                    gapMs = candidateMs;
                }
               
            }

            lastCaptureUs = chunk.captureUs;
            haveLastCapture = true;

            uint32_t now = millis();

            if (nextChunkDueMs == 0)
            {
                nextChunkDueMs = now;   // pehla chunk turant bhejo
            }

            if (now < nextChunkDueMs)
            {
                vTaskDelay(pdMS_TO_TICKS(nextChunkDueMs - now));
            }
            else if (now > nextChunkDueMs + 100)
            {
                
                nextChunkDueMs = now;
            }

            // --------------------------------------------------------
          
            size_t maxPayload = AUDIO_CHUNK_PAYLOAD;

            BLEConnection* conn = Bluefruit.Connection(activeConnHandle);
            if (conn != NULL)
            {
                uint16_t mtu = conn->getMtu();
                size_t usable = (mtu > 3) ? (size_t)(mtu - 3) : 20;
                if (usable < maxPayload) maxPayload = usable;
            }
            else
            {
                maxPayload = 20;   // safe fallback = default un-negotiated MTU
            }

            size_t offset = 0;

            while (offset < chunk.len)
            {
                if (!deviceConnected || lowPowerMode) break;

                size_t currentLen =
                    (chunk.len - offset < maxPayload)
                    ? (chunk.len - offset)
                    : maxPayload;

                bool sent = pAudioCharacteristic.notify(chunk.data + offset, currentLen);

                if (!sent)
                {
                    
                    vTaskDelay(pdMS_TO_TICKS(2));
                    continue;
                }

                offset += currentLen;
            }

          
            nextChunkDueMs += gapMs;
        }
    }
}


// ================================================================
// TOUCH SLEEP / WAKE
// ================================================================

// Touch interrupt: har tap ka edge pakadta hai (loop ke delay se miss nahi hota)
void touchTapISR()
{
    unsigned long now = millis();

    if (now - lastTapMs < TAP_DEBOUNCE_MS) return;
    lastTapMs = now;

    if (now - lastDoubleTapMs < DOUBLE_TAP_COOLDOWN_MS) return;

    if (tapCount == 0 || (now - firstTapMs) > DOUBLE_TAP_WINDOW_MS)
    {
        // pehla tap (ya pichla tap bahut purana tha)
        tapCount = 1;
        firstTapMs = now;
    }
    else
    {
        // window ke andar doosra tap -> DOUBLE TAP
        tapCount = 0;
        lastDoubleTapMs = now;
        doubleTapDetected = true;
    }
}

void configureTouchWakeup()
{
    pinMode(TOUCH_PIN, INPUT);
    attachInterrupt(digitalPinToInterrupt(TOUCH_PIN), touchTapISR,
                    (TOUCH_ACTIVE == HIGH) ? RISING : FALLING);
    Serial.println("Touch pin configured (D1). SoftDevice auto-wakes on GPIO activity.");
}

void handleTouchControl()
{
    if (!touchControlEnabled)   // APK se disable kiya hua hai -> touch bilkul ignore
    {
        doubleTapDetected = false;   // purane pending taps discard
        tapCount = 0;
        return;
    }

    // Single tap kuch nahi karta — sirf DOUBLE TAP par toggle
    if (!doubleTapDetected) return;
    doubleTapDetected = false;

    if (!lowPowerMode)
    {
        Serial.println("DOUBLE TAP -> SLEEP");
        lowPowerMode = true;
        powerTransitionPending = true;
    }
    else
    {
        Serial.println("DOUBLE TAP -> WAKE");
        lowPowerMode = false;
        wakeRequested = true;
    }
}


// ================================================================
// LED BREATHING EFFECT
// ================================================================

void updateLedBreathing()
{
    if (lowPowerMode)
    {
        writeLed(0);
        return;
    }

    unsigned long now = millis();
    if (now - lastLedUpdate < LED_FADE_INTERVAL) return;
    lastLedUpdate = now;

    ledBrightness += ledFadeAmount;

    if (ledBrightness >= 255)
    {
        ledBrightness = 255;
        ledFadeAmount = -5;
    }
    else if (ledBrightness <= 0)
    {
        ledBrightness = 0;
        ledFadeAmount = 5;
    }

    writeLed(ledBrightness);
}


// ================================================================
// CHARGING STATUS LED BREATHING / SOLID (D3)
// ================================================================

void updateChargeLed()
{

    bool vbusPresent = isVbusPresent();

    if (!vbusPresent)
    {
       
        chgLedBrightness = 0;
        chgLedFadeAmount = 5;   
        writeChgLed(0);
        return;
    }

   
    if (lastBatteryPercent >= 100)
    {
        chgLedBrightness = 255;
        chgLedFadeAmount = -5;
        writeChgLed(255);
        return;
    }

    bool isCharging = (digitalRead(CHG_STAT_PIN) == LOW);   // Low = Charging

    if (isCharging)
    {
        unsigned long now = millis();
        if (now - lastChgLedUpdate < LED_FADE_INTERVAL) return;
        lastChgLedUpdate = now;

        chgLedBrightness += chgLedFadeAmount;

        if (chgLedBrightness >= 255)
        {
            chgLedBrightness = 255;
            chgLedFadeAmount = -5;
        }
        else if (chgLedBrightness <= 0)
        {
            chgLedBrightness = 0;
            chgLedFadeAmount = 5;
        }

        writeChgLed(chgLedBrightness);
    }
    else
    {
        // VBUS  STAT = HIGH -> charging complete (Full) -> solid ON
        chgLedBrightness = 255;
        chgLedFadeAmount = -5;   
        writeChgLed(255);
    }
}


// ================================================================
// ENTER / EXIT LOW POWER
// ================================================================

void enterLowPowerMode()
{
    Serial.println("================================");
    Serial.println("ENTERING LOW POWER MODE");
    Serial.println("================================");

    if (bleSendTaskHandle != NULL) vTaskSuspend(bleSendTaskHandle);
    if (audioQueue != NULL) xQueueReset(audioQueue);

    stop_pdm();

    writeLed(0);

    Serial.println("PDM mic released.");
    Serial.println("BLE remains active.");
    Serial.println("SoftDevice automatic sleep will now take over.");

    powerTransitionPending = false;
}

void exitLowPowerMode()
{
    Serial.println("================================");
    Serial.println("EXITING LOW POWER MODE");
    Serial.println("================================");

    setup_pdm();

    if (bleSendTaskHandle != NULL) vTaskResume(bleSendTaskHandle);

    writeLed(0);
    ledBrightness = 0;
    ledFadeAmount = 5;

    Serial.println("PDM mic restarted.");
    Serial.println("Normal operation restored.");

    wakeRequested = false;
}


// ================================================================
// SETUP
// ================================================================

void setup()
{
    Serial.begin(115200);
    delay(500);

    Serial.println();
    Serial.println("================================");
    Serial.println("AURA PENDANT (XIAO nRF52840 Sense)");
    Serial.println("BLE + PDM AUDIO + BATTERY");
    Serial.println("APK LOW-POWER CONTROL");
    Serial.println("================================");

    // ------------------------------------------------------------
    // LED
    // ------------------------------------------------------------

    pinMode(LED_PIN, OUTPUT);
    writeLed(0);
    ledBrightness = 0;
    ledFadeAmount = 5;

    // ------------------------------------------------------------
    // CHARGING STATUS LED (D3)
    // ------------------------------------------------------------

    pinMode(CHG_LED_PIN, OUTPUT);
    writeChgLed(0);

    pinMode(CHG_STAT_PIN, INPUT);

    pinMode(CHG_CTRL_PIN, OUTPUT);
    digitalWrite(CHG_CTRL_PIN, HIGH);   // Fast Charge enable
    Serial.println("Fast charging enabled (CHG_CTRL = HIGH).");

    // ------------------------------------------------------------
    // TOUCH
    // ------------------------------------------------------------

    configureTouchWakeup();
    delay(1000);

    // ------------------------------------------------------------
    // ADC
    // ------------------------------------------------------------

    pinMode(VBAT_ENABLE, OUTPUT);
    digitalWrite(VBAT_ENABLE, HIGH);   // start disabled
    analogReadResolution(12);          // 0-4095, ESP32 code ke jaisa

    // ------------------------------------------------------------
    // RANDOM SEED (uECC RNG ke liye)
    // ------------------------------------------------------------

    randomSeed(analogRead(PIN_VBAT) ^ micros());
    uECC_set_rng(&uecc_rng);

    // ------------------------------------------------------------
    // FAST PAIR KEY
    // ------------------------------------------------------------


    uint8_t myKey[ANTISPOOF_PRIVKEY_LEN] = {0x73, 0xD5, 0x54, 0xC4, 0x58, 0x53, 0xCA, 0x3A, 0xCD, 0x42, 0x5B, 0x25, 0xA6, 0xF9, 0xF2, 0x7B, 0xF4, 0xAD, 0x22, 0x50, 0x0C, 0x55, 0x28, 0x76, 0x3F, 0xDA, 0x98, 0x87, 0xD1, 0xBB, 0x92, 0x56};
    provision_fastpair_key(myKey, ANTISPOOF_PRIVKEY_LEN);


    fastPairKeyLoaded = load_fastpair_key();

    // ------------------------------------------------------------
    // BATTERY FILTER INIT
    // ------------------------------------------------------------

    Serial.println("Initializing battery filter...");
    for (int i = 0; i < FILTER_SAMPLES; i++)
    {
        getBatteryPercentage();
        delay(10);
    }

    // ------------------------------------------------------------
    // PDM MIC
    // ------------------------------------------------------------

    setup_pdm();

    // ------------------------------------------------------------
    // BLE
    // ------------------------------------------------------------

    setup_ble();

    // ------------------------------------------------------------
    // AUDIO QUEUE
    // ------------------------------------------------------------

    audioQueue = xQueueCreate(24, sizeof(AudioChunk));
    if (audioQueue == NULL)
    {
        Serial.println("ERROR: Audio queue creation failed!");
    }

   
    xTaskCreate(
        bleSendTask,
        "ble_send",
        4096,
        NULL,
        1,
        &bleSendTaskHandle
    );

    Serial.println();
    Serial.println("================================");
    Serial.println("LIVE STREAMING MODE READY");
    Serial.println("APK / TOUCH POWER CONTROL:");
    Serial.println("  SLEEP -> Low Power Mode");
    Serial.println("  WAKE  -> Normal Mode");
    Serial.println("  TOUCH -> Toggle Sleep/Wake");
    Serial.println("================================");
}


// ================================================================
// LOOP
// ================================================================

void loop()
{
    unsigned long currentMillis = millis();

    handleTouchControl();
       //new feature

    handleChargerSleep(); 
    updateLedBreathing();
    updateChargeLed();


 

    
    if (deviceConnected && !mtuDebugPrinted && (currentMillis - connectTimestamp > 3000))
    {
        BLEConnection* mtuConn = Bluefruit.Connection(activeConnHandle);
        if (mtuConn != NULL)
        {
            Serial.println("================================");
            Serial.printf("[DEBUG] Negotiated MTU after connect: %d bytes\n", mtuConn->getMtu());
            Serial.println("================================");
            mtuDebugPrinted = true;
        }
    }

    if (lowPowerMode && powerTransitionPending)
    {
        enterLowPowerMode();
    }

    if (!lowPowerMode && wakeRequested)
    {
        exitLowPowerMode();
    }

    if (currentMillis - lastBatteryCheck >= BATTERY_INTERVAL)
    {
        lastBatteryCheck = currentMillis;

        uint8_t batPercent = getBatteryPercentage();

        if (deviceConnected)
        {
            blebas.write(batPercent);
            blebas.notify(batPercent);
            Serial.println("Battery level notified to client.");

            BLEConnection* dbgConn = Bluefruit.Connection(activeConnHandle);
            if (dbgConn != NULL)
            {
                Serial.printf("[DEBUG] Current negotiated MTU: %d bytes\n", dbgConn->getMtu());
            }
        }
    }

    if (lowPowerMode)
    {
        
        delay(100);
        return;
    }

    delay(10);
}