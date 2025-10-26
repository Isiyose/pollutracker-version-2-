#include <SPI.h>
#include <SD.h>
#include <Wire.h>
#include "RTClib.h"
#include <SoftwareSerial.h>

// ================= PIN DEFINITIONS =================
#define WE_PIN A0
#define AE_PIN A1
#define CAL_BUTTON 2
#define STATUS_LED 3
#define SD_CS 10

#define S8_SERIAL Serial1          // CO2 sensor (pins 18=TX1, 19=RX1)
#define GSM_RX 7                   // SIM900 RX
#define GSM_TX 8                   // SIM900 TX
SoftwareSerial gprsSerial(GSM_RX, GSM_TX);

// === Alphasense ISB channels ===
#define NO2_WE_PIN A2
#define NO2_AE_PIN A3
#define NO_WE_PIN  A4
#define NO_AE_PIN  A5

// ================= GLOBAL OBJECTS =================
RTC_DS3231 rtc;
File dataFile;

// ================= FILES =================
const char mainFile[] = "pollutv2.CSV"; // shorter name, no spaces

// ================= CONSTANTS =================
const float VREF = 5.0;
const int ADC_RES = 1023;
const int NUM_SAMPLES = 15;
const unsigned long LOG_INTERVAL = 30000;     // 30 seconds
const unsigned long UPLOAD_INTERVAL = 180000; // 3 minutes
const int LINES_PER_UPLOAD = 10;

// === OX sensor calibration ===
const float WE_OX_nA_per_ppb = -0.36;
const float transimpedance_gain = 499000.0;

// === NO2 and NO calibration ===
#define NO2_SENSITIVITY -312.5
#define NO_SENSITIVITY 530.0
#define ISB_TIA_GAIN 499000.0

// === VARIABLES ===
unsigned int co2Value = 0;
float zeroOffset = 0.0;
unsigned long lastLog = 0;
unsigned long lastUpload = 0;
unsigned long lastSentLine = 0;

// === ThingSpeak ===
String apiKey = "1OAT065C2TAFHEPZ";  // <-- Replace with your ThingSpeak API key
const char apn[] = "mtngprs.com";      // APN for MTN Rwanda

// ================= SETUP =================
void setup() {
  pinMode(CAL_BUTTON, INPUT_PULLUP);
  pinMode(STATUS_LED, OUTPUT);
  digitalWrite(STATUS_LED, LOW);

  Serial.begin(9600);
  S8_SERIAL.begin(9600);
  gprsSerial.begin(9600);
  Wire.begin();

  // RTC
  if (!rtc.begin()) { while(1); }
  if (rtc.lostPower()) rtc.adjust(DateTime(F(__DATE__), F(__TIME__)));

  // SD card
  pinMode(SD_CS, OUTPUT); // ensure CS is output
  if (!SD.begin(SD_CS)) {
    Serial.println("❌ SD initialization failed!");
    while(1);
  }

  if (!SD.exists(mainFile)) {
    dataFile = SD.open(mainFile, FILE_WRITE);
    if (dataFile) {
      dataFile.println("Date,Time,OX(ppb),CO2(ppm),NO2(ppm),NO(ppm)");
      dataFile.close();
      Serial.println("✅ SD file created");
    } else {
      Serial.println("❌ Could not create SD file!");
    }
  }

  calibrateZero();
  Serial.println("System ready");
}

// ================= LOOP =================
void loop() {
  unsigned long now = millis();

  // --- Log every 30 seconds ---
  if (now - lastLog >= LOG_INTERVAL) {
    lastLog = now;

    float ox = measure_OX();
    float no2, no;
    measure_NO2_NO(no2, no);

    requestCO2();
    delay(200);
    if (S8_SERIAL.available() >= 7) {
      byte resp[7]; 
      for (int i = 0; i < 7; i++) resp[i] = S8_SERIAL.read();
      validateResponse(resp);
    }

    logToSD(ox, co2Value, no2, no);
  }

  // --- Upload every 3 minutes ---
  if (now - lastUpload >= UPLOAD_INTERVAL) {
    lastUpload = now;
    uploadLines();
  }
}

// ================= LOGGING =================
void logToSD(float ox, float co2, float no2, float no) {
  DateTime t = rtc.now();
  String line = formatDate(t) + "," + formatTime(t) + "," +
                String(ox, 1) + "," + String(co2) + "," +
                String(no2, 3) + "," + String(no);

  dataFile = SD.open(mainFile, FILE_WRITE);
  if (dataFile) {
    dataFile.println(line);
    dataFile.close();
    Serial.println("✅ Logged to SD: " + line);
    blinkLED(2); // blink 2 times for SD
  } else {
    Serial.println("❌ Could not open SD file for writing!");
  }
}

// ================= UPLOAD LINES =================
void uploadLines() {
  File file = SD.open(mainFile);
  if (!file) {
    Serial.println("❌ Could not open SD file for upload!");
    return;
  }

  unsigned long currentLine = 0;
  int linesSent = 0;

  while (file.available() && linesSent < LINES_PER_UPLOAD) {
    String line = file.readStringUntil('\n');
    line.trim();
    currentLine++;
    if (currentLine <= lastSentLine) continue;
    if (line.startsWith("Date")) continue;

    int idx[6];
    idx[0] = line.indexOf(',');
    idx[1] = line.indexOf(',', idx[0]+1);
    idx[2] = line.indexOf(',', idx[1]+1);
    idx[3] = line.indexOf(',', idx[2]+1);
    idx[4] = line.indexOf(',', idx[3]+1);
    idx[5] = line.lastIndexOf(',');

    if (idx[0]>=0 && idx[5]>=0) {
      float ox = line.substring(idx[2]+1, idx[3]).toFloat();
      float co2 = line.substring(idx[3]+1, idx[4]).toFloat();
      float no2 = line.substring(idx[4]+1, idx[5]).toFloat();
      float no  = line.substring(idx[5]+1).toFloat();

      sendDataToThingSpeak(ox, co2, no2, no);
      linesSent++;
      delay(1500);
    }
  }

  lastSentLine += linesSent;
  file.close();
}

// ================= THINGSPEAK =================
void sendDataToThingSpeak(float ox, float co2, float no2, float no) {
  Serial.println("➡️ Sending data to ThingSpeak...");
  gprsSerial.println("AT"); delay(500);
  gprsSerial.println("AT+CPIN?"); delay(500);
  gprsSerial.println("AT+CREG?"); delay(500);
  gprsSerial.println("AT+CGATT?"); delay(500);
  gprsSerial.println("AT+CIPSHUT"); delay(500);
  gprsSerial.println("AT+CIPMUX=0"); delay(500);
  gprsSerial.print("AT+CSTT=\""); gprsSerial.print(apn); gprsSerial.println("\"");
  delay(1000);
  gprsSerial.println("AT+CIICR"); delay(1500);
  gprsSerial.println("AT+CIFSR"); delay(500);
  gprsSerial.println("AT+CIPSTART=\"TCP\",\"api.thingspeak.com\",\"80\""); delay(3000);

  String url = "GET /update?api_key=" + apiKey +
               "&field1=" + String(ox,2) +
               "&field2=" + String(co2) +
               "&field3=" + String(no2,3) +
               "&field4=" + String(no,3) +
               " HTTP/1.1\r\nHost: api.thingspeak.com\r\nConnection: close\r\n\r\n";

  gprsSerial.print("AT+CIPSEND\r\n"); delay(500);
  gprsSerial.print(url);
  gprsSerial.write(26);
  delay(3000);
  gprsSerial.println("AT+CIPSHUT"); delay(500);

  Serial.println("✅ Data sent to ThingSpeak");
  blinkLED(4); // blink 4 times for ThingSpeak
}

// ================= LED Helper =================
void blinkLED(int times) {
  for(int i=0; i<times; i++) {
    digitalWrite(STATUS_LED,HIGH);
    delay(200);
    digitalWrite(STATUS_LED,LOW);
    delay(200);
  }
}

// ================= SENSOR HELPERS =================
String formatDate(DateTime t) {
  char buf[11]; sprintf(buf, "%04d-%02d-%02d", t.year(), t.month(), t.day());
  return String(buf);
}

String formatTime(DateTime t) {
  char buf[9]; sprintf(buf, "%02d:%02d:%02d", t.hour(), t.minute(), t.second());
  return String(buf);
}

float averageAnalog(int pin, int samples) {
  float sum=0;
  for(int i=0;i<samples;i++){ sum+=analogRead(pin)*(VREF/ADC_RES); delay(5); }
  return sum/samples;
}

float measure_OX() {
  float weV=averageAnalog(WE_PIN,NUM_SAMPLES);
  float aeV=averageAnalog(AE_PIN,NUM_SAMPLES);
  float deltaV=weV-aeV-zeroOffset;
  float current_nA=(deltaV/transimpedance_gain)*1e9;
  float ox_ppb=-current_nA/WE_OX_nA_per_ppb;
  if(ox_ppb<0) ox_ppb=0; if(ox_ppb>25000) ox_ppb=25000;
  return ox_ppb;
}

void measure_NO2_NO(float &NO2_ppm,float &NO_ppm){
  float NO2_WE=averageAnalog(NO2_WE_PIN,NUM_SAMPLES);
  float NO2_AE=averageAnalog(NO2_AE_PIN,NUM_SAMPLES);
  float NO_WE =averageAnalog(NO_WE_PIN,NUM_SAMPLES);
  float NO_AE =averageAnalog(NO_AE_PIN,NUM_SAMPLES);

  float NO2_diff=NO2_WE-NO2_AE;
  float NO2_current=(NO2_diff*1e9)/ISB_TIA_GAIN;
  float NO_diff=NO_WE-NO_AE;
  float NO_current=(NO_diff*1e9)/ISB_TIA_GAIN;

  NO2_ppm=abs(NO2_current/NO2_SENSITIVITY);
  NO_ppm=NO_current/NO_SENSITIVITY;
}

void calibrateZero() {
  float sum=0;
  for(int i=0;i<150;i++){
    float weV=analogRead(WE_PIN)*(VREF/ADC_RES);
    float aeV=analogRead(AE_PIN)*(VREF/ADC_RES);
    sum+=(weV-aeV); delay(10);
  }
  zeroOffset=sum/150;
}

bool requestCO2() {
  while(S8_SERIAL.available()) S8_SERIAL.read();
  byte requestFrame[8]={0xFE,0x04,0x00,0x03,0x00,0x01,0,0};
  uint16_t crc=modbusCRC(requestFrame,6);
  requestFrame[6]=crc&0xFF; requestFrame[7]=crc>>8;
  S8_SERIAL.write(requestFrame,8); return true;
}

bool validateResponse(byte response[7]){
  if(response[0]!=0xFE||response[1]!=0x04||response[2]!=0x02) return false;
  uint16_t r=(response[6]<<8)|response[5];
  uint16_t c=modbusCRC(response,5);
  if(r!=c) return false;
  co2Value=(response[3]<<8)|response[4];
  return true;
}

uint16_t modbusCRC(byte *buf,int len){
  uint16_t crc=0xFFFF;
  for(int pos=0;pos<len;pos++){
    crc^=(uint16_t)buf[pos];
    for(int i=8;i!=0;i--){ if(crc & 0x0001){crc>>=1;crc^=0xA001;}else crc>>=1; }
  }
  return crc;
}
