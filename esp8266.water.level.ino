//Libraries
#include <FS.h>
#include <ArduinoJson.h>     // 5.13.5 !!

#include <ESP8266WebServer.h>

#include <cnn.h>
#include "sensor_JSN-SR04T.h"

// This is for each variable to use it's real size when stored
// in the EEPROM
#pragma pack(push, 1)

#define BOARD_ID "tank.Z"
// vera assisted: build 278, memory leaks fixed
#define VERSION "20261231.279"

//EEPROM
#define EEPROM_SIZE 4096
#define RESERVED_BYTES 10
#define COUNTER_SLOTS 10

#define CURRENT_COUNTER_SLOT_ADDRESS 0   // 1 byte
#define MAX_WRITES 100000                // theorically 10000
#define WARNINGS_ADDRESS 1               // bitmap supporting 8 predefined warnings
#define BOOTS_ADDRESS 2                  // 2 bytes

#define WARNING_COUNTER_SLOTS_ROTATED  1 // counter slots were exhaested and ressetted to 1
#define WARNING_STORAGE_IS_FULL 2
#define WARNING_2 4
#define WARNING_3 8
#define WARNING_4 16
#define WARNING_5 32
#define WARNING_6 64
#define WARNING_7 128

#define FLUSH_BATCH_SIZE 50

// Booted without WiFi there is no time, so no reading can be stored: retry from scratch after this
#define RESTART_WITHOUT_TIME_MS (15UL * 60UL * 1000UL)

#define REC_NEVER_USED 0
#define REC_IN_USE 1
#define REC_FLUSHED 2

// 10 bytes are reserver for general data
// we reserve space for 10 counters, 4 byte each
// for each counter, first two bytes is the number
// of write operations on the counter
// the second two bytes is the counter itself
// #define RECORDS_BASE_ADDRESS RESERVED_BYTES + 4 * COUNTER_SLOTS 
//\\ EEPROM

#define RSSI_MAX -50  // maximum strength of signal in dBm
#define RSSI_MIN -100 // minimum strength of signal in dBm

// WiFiManager parameteres
#define SERVER_LABEL "SERVER_IP"

// Reset Button
#define RESET_BUTTON 14
unsigned long rb_last_change = 0;
int rb_required_time = 3;
boolean time_to_reset = false;

App *app = NULL;
SR04T_sensor* sensor = NULL;

//flag for saving data
bool shouldSaveConfig = false;

//callback notifying us of the need to save config
void saveConfigCallback () {
  Serial.println("Should save config");
  shouldSaveConfig = true;
}

typedef struct
{
  byte flag;
  unsigned long timestamp;
  unsigned short value;
} Reading;

unsigned short int RECORDS_BASE_ADDRESS = RESERVED_BYTES + 4 * COUNTER_SLOTS;
unsigned short int MAX_RECORDS = (EEPROM_SIZE - RECORDS_BASE_ADDRESS)/sizeof(Reading) -1;
// TODO review that -1. It's not the best approach

int counter = 0; // number of registers in EEPROM
int lastReading = 0;
char buffer[200];

// prototipes
void flushStoredData();

// vera assisted: readings waiting for the server now live in small files of the flash file system, which spreads
// the wear and survives a power cut. Each file is deleted once all of it has been sent; nothing is rewritten.
// The old EEPROM store stays as a fallback and whatever it holds is still sent.
#define QUEUE_PREFIX "/q/"
#define SEGMENT_RECORDS 200
#define MAX_SEGMENTS 100            // 20000 readings, about two weeks at one a minute
#define QUEUE_SPARE_BYTES 32768UL   // never fill the file system: the configuration lives there too
typedef struct { uint32_t timestamp; uint16_t value; } Queued;
long firstSegment = -1, lastSegment = -1;
unsigned long queued = 0, sentOfFirst = 0;

String segmentPath(long n){
  return String(QUEUE_PREFIX) + String(n);
}

size_t segmentSize(long n){
  File f = SPIFFS.open(segmentPath(n), "r");
  if (!f) return 0;
  size_t size = f.size();
  f.close();
  return size;
}

// what was left from before the restart
void queueScan(){
  firstSegment = lastSegment = -1;
  queued = sentOfFirst = 0;
  Dir dir = SPIFFS.openDir(QUEUE_PREFIX);
  while (dir.next()){
    long n = dir.fileName().substring(strlen(QUEUE_PREFIX)).toInt();
    if (firstSegment < 0 || n < firstSegment) firstSegment = n;
    if (n > lastSegment) lastSegment = n;
    queued += dir.fileSize() / sizeof(Queued);
  }
}

bool queueStore(uint32_t timestamp, uint16_t value){
  FSInfo info;
  if (!SPIFFS.info(info) || info.totalBytes - info.usedBytes < QUEUE_SPARE_BYTES) return false;
  size_t size = lastSegment < 0 ? 0 : segmentSize(lastSegment);
  // a new file when the last one is full, or was left with half a record by a power cut
  if (lastSegment < 0 || size >= SEGMENT_RECORDS * sizeof(Queued) || size % sizeof(Queued)){
    if (lastSegment >= 0 && lastSegment - firstSegment + 1 >= MAX_SEGMENTS) return false;
    lastSegment++;
    if (firstSegment < 0) firstSegment = lastSegment;
  }
  File f = SPIFFS.open(segmentPath(lastSegment), "a");
  if (!f) return false;
  Queued record = {timestamp, value};
  bool ok = f.write((const uint8_t*)&record, sizeof(record)) == sizeof(record);
  f.close();
  if (ok) queued++;
  return ok;
}

void queueDropFirst(){
  SPIFFS.remove(segmentPath(firstSegment));
  sentOfFirst = 0;
  if (firstSegment >= lastSegment) firstSegment = lastSegment = -1;
  else firstSegment++;
  if (firstSegment < 0) queued = 0;
}

void queueClear(){
  while (firstSegment >= 0) queueDropFirst();
}

unsigned long pendingReadings(){
  return queued + readCounter();
}
void registerNewReading();

ESP8266WebServer restServer(80);

// This values  will depend on what the user configures
// on the  WifiManager on the first connection
char server[16];
char log_server[30];
char baseURL[30];

//OLED
#include <SPI.h>
#include <Wire.h>
#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>

boolean displayInitialized = false;

#define SCREEN_WIDTH 128 // OLED display width, in pixels
#define SCREEN_HEIGHT 64 // OLED display height, in pixels

// Declaration for an SSD1306 display connected to I2C (SDA, SCL pins)
#define OLED_RESET     -1 // Reset pin # (or -1 if sharing Arduino reset pin)

// SCL is GPI05
// SDA is GPI04
Adafruit_SSD1306 display(SCREEN_WIDTH, SCREEN_HEIGHT, &Wire, OLED_RESET);

static const unsigned char PROGMEM wifi_bmp[] = 
{
0x00, 0x00, 0x00, 0x00, 0x07, 0xe0, 0x1f, 0xf8, 0x70, 0x0e, 0xe0, 0x07, 0x07, 0xe0, 0x1e, 0x78,
0x18, 0x18, 0x03, 0xc0, 0x07, 0xe0, 0x00, 0x00, 0x01, 0x80, 0x01, 0x80, 0x00, 0x00, 0x00, 0x00
};

static const unsigned char PROGMEM nowifi_bmp[] = 
{
0x00, 0x01, 0x00, 0x3e, 0x01, 0xfe, 0x00, 0xfe, 0x00, 0xfe, 0x01, 0xfe, 0x03, 0x3c, 0x20, 0x3c,
0x30, 0x64, 0x38, 0x40, 0x7c, 0x00, 0x7e, 0x00, 0x7f, 0x00, 0x7f, 0x80, 0x7c, 0x00, 0x80, 0x00
};

static const unsigned char PROGMEM send_bmp[] = 
{
0x00, 0x00, 0x09, 0x00, 0x04, 0x00, 0x00, 0x80, 0x02, 0x40, 0x01, 0x20, 0x00, 0x80, 0x00, 0x90,
0x00, 0x90, 0x00, 0x80, 0x01, 0x20, 0x02, 0x40, 0x00, 0x80, 0x04, 0x00, 0x09, 0x00, 0x00, 0x00
};

static const unsigned char PROGMEM store_bmp[] = 
{
0x7f, 0xfc, 0xe0, 0x6e, 0xe0, 0x6f, 0xe0, 0x6f, 0xe0, 0x6f, 0xe0, 0x2f, 0xff, 0xff, 0xff, 0xff,
0xc0, 0x03, 0xc0, 0x03, 0xc0, 0x03, 0xc0, 0x03, 0xc0, 0x03, 0xc0, 0x03, 0xc0, 0x03, 0x7f, 0xfe
};

static const unsigned char PROGMEM disconnected_bmp[] = 
{
0x00, 0x01, 0x00, 0x3e, 0x01, 0xfe, 0x00, 0xfe, 0x00, 0xfe, 0x01, 0xfe, 0x03, 0x3c, 0x20, 0x3c,
0x30, 0x64, 0x38, 0x40, 0x7c, 0x00, 0x7e, 0x00, 0x7f, 0x00, 0x7f, 0x80, 0x7c, 0x00, 0x80, 0x00
};

static const unsigned char PROGMEM connected_bmp[] = 
{
0x00, 0x01, 0x00, 0x02, 0x00, 0x64, 0x00, 0xf8, 0x07, 0xf8, 0x0b, 0xfc, 0x0d, 0xfc, 0x1e, 0xf8,
0x1f, 0x78, 0x3f, 0xb0, 0x3f, 0xd0, 0x1f, 0xe0, 0x1f, 0x00, 0x26, 0x00, 0x40, 0x00, 0x80, 0x00
};

static const unsigned char PROGMEM warning_bmp[] = {
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x80, 0x01, 0x80, 0x02, 0x40, 0x06, 0x60, 0x06, 0x60, 
	0x0e, 0x70, 0x1f, 0xf8, 0x1e, 0x78, 0x3e, 0x7c, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00
};

void clearSection(int x, int y, int x1, int y1){
  display.fillRect(x, y, x1, y1, 0);
  display.display();
}

void drawTank(){
  sensor->draw(&display, lastReading);
}

void drawStore(){
  display.drawBitmap(94, 0, store_bmp, 16, 16, 1);
  display.display();
}

void drawSend(){
  display.drawBitmap(94, 0, send_bmp, 16, 16, 1);
  display.display();
}

void updateDisplay(){

  if (!displayInitialized) {
    Serial.println("Display not initialized");
    return;
  }

  display.clearDisplay();

  drawTank();

  if (readWarnings()){
      display.drawBitmap(18, 0, warning_bmp, 16, 16, 1);
  }

  if (isServerAlive()){
      display.drawBitmap(0, 0, connected_bmp, 16, 16, 1);
  }
  else
  {
      display.drawBitmap(0, 0, disconnected_bmp, 16, 16, 1);
  }

  if (WiFi.status() == WL_CONNECTED){
      display.drawBitmap(112, 0, wifi_bmp, 16, 16, 1);
  }
  else
  {
      display.drawBitmap(112, 0, nowifi_bmp, 16, 16, 1);
  }

  display.setTextSize(1);             // Normal 1:1 pixel scale
  display.setTextColor(WHITE);        // Draw white text
  display.setCursor(0,18);            

  display.setCursor(40,5);            
  display.print(BOARD_ID);

  display.setCursor(0,18);
  display.print(sensor->READ_LABEL);
  display.setCursor(46,18);            
  display.print(lastReading);

  unsigned long counter = pendingReadings();   // vera assisted
  display.setCursor(0,26);            
  display.print("Local: ");
  display.setCursor(46,26);            
  display.print(counter);

  display.setCursor(0,48);            
  display.print(VERSION);

  display.setCursor(0,56);            
  display.print(app->IP);

  display.display();
}

void initOLED(){

  // SSD1306_SWITCHCAPVCC = generate display voltage from 3.3V internally
  if(display.begin(SSD1306_SWITCHCAPVCC, 0x3C)) { 
    Serial.println("SSD1306 found and intialized");
    displayInitialized = true;
  }
  else {
    Serial.println("SSD1306 allocation failed");
  }

  // Show initial display buffer contents on the screen --
  // the library initializes this with an Adafruit splash screen.
  display.display();
  delay(2000); // Pause for 2 seconds
}

// vera assisted: the display asks every second. Pinging that often kept the board busy, and frozen for seconds at a
// time with the server down (no web, no OTA). The answer is now remembered.
#define SERVER_CHECK_MS (30UL * 1000UL)
bool serverAlive = false;
unsigned long serverChecked = 0;

// vera assisted: asks the server now
bool checkServer(){
    char url[40];
    snprintf(url, sizeof(url), "%s/ping", baseURL);
    serverAlive = app->send(url);
    serverChecked = millis();
    return serverAlive;
}

// vera assisted: last known state, refreshed when it is older than SERVER_CHECK_MS
bool isServerAlive(){
    if (serverChecked == 0 || millis() - serverChecked > SERVER_CHECK_MS){
        return checkServer();
    }
    return serverAlive;
}

void registerNewReading(){
  int distance;
  int counter;
  char buffer[100];

  // some attempts to read a value from sensor
  for (int i=0; i<10; i++){
      distance = sensor->read();
      if (distance != -1){
        break;
      }
      delay(20);
  }

  if (distance <= 0){
    app->log("Error reading value from sensor");
    return;
  }

  sprintf(buffer, "LOG: read distance is %d", distance);
  app->log(buffer);

  int litres = sensor->calcLitres(distance);
  lastReading = litres;

  unsigned long now = app->getEpochSeconds();
  if (now){
    sprintf(buffer, "%s/add/%d:%d", baseURL, now, litres);

    // try to send to the server
    // if fails, store locally for further retrying
    if (app->send(buffer)){
      drawSend();
      sprintf(buffer, "Sent %d:%d", now, litres);
      app->log(buffer);
    }
    else{
      drawStore();
      // vera assisted: to the file queue; only if that fails, to the old EEPROM store
      if (!queueStore(now, litres)) counter = writeReading(now, litres);
    }
        
  }
  else{
      app->log("Warning: Not handling reading as time is not synced");
  }

}

// Returns how many were sent. After a power cut the current file is sent again from its start: the server stores
// each reading by its own time, so nothing is duplicated.
unsigned short int queueFlush(){
  unsigned short int sent = 0;
  char url[100];
  while (firstSegment >= 0 && sent < FLUSH_BATCH_SIZE){
    File f = SPIFFS.open(segmentPath(firstSegment), "r");
    if (!f){ queueDropFirst(); continue; }
    unsigned long records = f.size() / sizeof(Queued);
    Queued record;
    f.seek(sentOfFirst * sizeof(Queued), SeekSet);
    while (sentOfFirst < records && sent < FLUSH_BATCH_SIZE){
      if (f.read((uint8_t*)&record, sizeof(record)) != sizeof(record)) break;
      snprintf(url, sizeof(url), "%s/add/%u:%u", baseURL, record.timestamp, record.value);
      if (!app->send(url)){ f.close(); return sent; }
      drawSend();
      sentOfFirst++;
      sent++;
      if (queued) queued--;
      yield();
    }
    f.close();
    if (sentOfFirst >= records) queueDropFirst();
    else if (sent < FLUSH_BATCH_SIZE) break;
  }
  return sent;
}

void flushStoredData(){

  if (firstSegment >= 0 && WiFi.status() == WL_CONNECTED && checkServer()){
    char note[60];
    snprintf(note, sizeof(note), "[QUEUE] %u sent, %lu left", queueFlush(), queued);
    app->log(note);
    removeWarning(WARNING_STORAGE_IS_FULL);
    updateDisplay();
  }

  Reading reading;  
  unsigned short int counter = readCounter();
  unsigned short int cursor = 0;
  unsigned short int regAddress;
  short int value;
  bool errors = false;
  byte flag;
  unsigned short int recNum;
  unsigned short int sent = 0;
  int regSize = sizeof(reading);
  char buffer[100];
 
  // You have to start server.py at BASE_URL
  if (!checkServer()){
    sprintf(buffer, "[FLUSH_STORED_DATA] Server doesn't respond. I'll try later.");
    app->log(buffer);
    return;
  }

  if (WiFi.status() != WL_CONNECTED){
    app->log("[FLUSH_STORED_DATA] Skipping. I'm not connected to the WIFI :-/.");
    return;
  }

  if (counter == 0){
      app->log("[FLUSH_STORED_DATA] Nothing to send");
      return;
  }

  for (regAddress = RECORDS_BASE_ADDRESS; regAddress < EEPROM_SIZE; regAddress += regSize){

      if (counter == 0 || sent >= FLUSH_BATCH_SIZE){
         break;
      }
      
      EEPROM.get(regAddress, reading);

      // if value is REC_FLUSHED that register was already sent
      // 0 the position hasn't been used yet
      if (reading.flag == REC_FLUSHED){
        continue;
      }

      // flag 0 means that position or higher have never been used
      if (reading.flag == REC_NEVER_USED){
        return;
      }

      recNum = (regAddress - RECORDS_BASE_ADDRESS)/regSize;
      sprintf(buffer, "%s/add/%d:%d", baseURL, reading.timestamp, reading.value);

      if (!app->send(buffer)){
        sprintf(buffer, "[FLUSH_STORED_DATA] Error sending record [%d]", recNum);
        app->log(buffer);
        errors = true;
        if (!checkServer()){
          sprintf(buffer, "[FLUSH_STORED_DATA] Server doesn't respond. I'll try later.");
          app->log(buffer);
          break;
        }

      }
      else
      {
        drawSend();
        counter = decCounter();
        sent ++;
        
        sprintf(buffer, "[FLUSH_STORED_DATA] Success sending record [%d] (%d left)", recNum, readCounter());
        app->log(buffer);

        // We don't want to write the whole struct to save write cycles
        flag = REC_FLUSHED;
        EEPROM.write(regAddress, flag);
        EEPROM.commit();

        removeWarning(WARNING_STORAGE_IS_FULL);

        updateDisplay();
      }

  }

  if (!errors){
      sprintf(buffer, "[FLUSH_STORED_DATA] %d records sent", sent);
      // to correct a buggy counter out of sync error that sometimes happens
      if (sent == 0){
        writeCounter(0);
      }
  } else {
      sprintf(buffer, "[FLUSH_STORED_DATA] %d records sent [errors]", sent);    
  }
  
  app->log(buffer);

}

unsigned short int incCounter(){
  counter = readCounter() + 1;
  writeCounter(counter);
  return counter;
}

unsigned short int decCounter(){
  counter = readCounter() - 1;
  writeCounter(counter);
  return counter;
}

byte readWarnings(){
  byte warnings;   
  warnings = EEPROM.read(WARNINGS_ADDRESS);
  return warnings;
}

void removeWarnings(){
  EEPROM.write(WARNINGS_ADDRESS, 0);
  EEPROM.commit();
}

byte removeWarning(byte warning){
  byte warnings = readWarnings();
  if (!(warnings & warning)){ // vera assisted: bit test, && made any warning match
    // warning was not set. nothing to remove
    return warnings;
  }
  warnings &= ~warning; // vera assisted: clear, never toggle
  EEPROM.write(WARNINGS_ADDRESS, warnings);
  EEPROM.commit();
  return warnings;
}

byte addWarning(byte warning){
  byte warnings = readWarnings();
  warnings |= warning;
  EEPROM.write(WARNINGS_ADDRESS, warnings);
  EEPROM.commit();
  return warnings;
}

unsigned short int readCounter(){
  byte counterAddress;   
  unsigned short int counter;
  EEPROM.get(CURRENT_COUNTER_SLOT_ADDRESS, counterAddress);
  EEPROM.get(counterAddress + 2, counter); // skip counter writes: 2 bytes
  return counter;
}

int getCounterSlot(){
  byte counterAddress;
  int counterSlot;

  EEPROM.get(CURRENT_COUNTER_SLOT_ADDRESS, counterAddress);
  counterSlot = (counterAddress-RESERVED_BYTES-1)/4 + 1;
  return counterSlot;
}

void writeCounter(unsigned short int counter){
  byte counterAddress;
  int counterSlot;
  unsigned short int counterWrites;

  EEPROM.get(CURRENT_COUNTER_SLOT_ADDRESS, counterAddress);
  EEPROM.get(counterAddress, counterWrites);

  counterSlot = getCounterSlot();

  if (counterWrites >= MAX_WRITES){
    // We are about to reach the 10K writes limit ...
    // moving to the next slot

    //sprintf(buffer, "Counter slot %d reaching the limit of %d writings", counterSlot, MAX_WRITES);
    //app->log(buffer);

    if (counterSlot <  COUNTER_SLOTS){
        counterSlot ++;
        counterAddress += 4; // each counter is 2 byte for n of writes + 2 bytes for the counter
        sprintf(buffer, "Counter slot moved to slot %d", counterSlot);
        app->log(buffer);
    }
    else{
        sprintf(buffer, "WARNING. Counter slots exhausted. Resetting to slot 1. Writes might start to fail soon");
        addWarning(WARNING_COUNTER_SLOTS_ROTATED);
        app->log(buffer);
        counterSlot = 1;
        counterAddress = 1;
    }

    counterWrites = 0;

    EEPROM.write(CURRENT_COUNTER_SLOT_ADDRESS, counterAddress);
  }

  EEPROM.put(counterAddress, counterWrites+1);
  EEPROM.put(counterAddress + 2, counter);
  
  //sprintf(buffer, "counter slot: %d, numwrites: %d", counterSlot, counterWrites+1);
  //app->log(buffer);

  if (!EEPROM.commit()) {
    app->log("Commit failed writing counter changes");
  }
}

int writeReading(unsigned long in_timestamp, short int in_value){
  
  int address;
  int regAddress;
  unsigned short int counter = readCounter();
 
  //sprintf(buffer, "writeReading %d %d", counter, MAX_RECORDS);
  //app->log(buffer);

  if (counter >= MAX_RECORDS){
    addWarning(WARNING_STORAGE_IS_FULL);
    app->log("WARNING. Local storage is full");
    return -1;
  }

  Reading newReading;
  Reading record;
  Reading currentReading;
  
  newReading.timestamp = in_timestamp;
  newReading.value = in_value;
  newReading.flag = REC_IN_USE;

  int regSize = sizeof(newReading);
  byte flag;

  for (address=RECORDS_BASE_ADDRESS; address < EEPROM_SIZE - regSize; address += regSize){
      EEPROM.get(address, flag);
      // flag is a used position
      if (flag != REC_IN_USE){
        EEPROM.put(address, newReading);
        EEPROM.commit();
        counter = incCounter();        
        sprintf(buffer, "Locally stored [%d of %d] %d:%d", counter, MAX_RECORDS, in_timestamp, in_value);
        app->log(buffer);
        break;
      }      
  }  

  return counter;
}

void dumpEEPROM(){

  unsigned short _byte;
  int offset = 0;
  int n = -1;
  boolean usingDefault = true;

  int freeRAM = ESP.getFreeHeap();

  sprintf(buffer, "free RAM = %d", freeRAM);
  app->log(buffer);
  
  if ( restServer.hasArg("n") ) {
    n = restServer.arg("n").toInt();
    usingDefault = false;
  }
  else {
    n = 10;
  }

  // the answer is built on the stack, which is only 4 KB
  n = constrain(n, 1, 100);

  if ( n*12 > freeRAM) {
     restServer.send(200, "text/plain", "Not enough free RAM. Try to request less positions\n");
     return;
  }

  char buffer[n*12 + 64];  // room for the header line

  if ( usingDefault ){
    sprintf(buffer, "'n' hasn't been specified. Defaulting to 10\n\n");
    offset=strlen(buffer);
    n = 10;
  }

  for (int i = 0; i < n; i++) {
    _byte = EEPROM.read(i);
    offset += sprintf(buffer + offset, "0x%04X: %d\n",i ,_byte);
  }

  restServer.send(200, "text/plain", buffer);
}

void resetEEPROM(){
  int t0 = millis();
  queueClear();   // vera assisted: it clears the local readings, wherever they are
  for (int i=0; i < EEPROM_SIZE; i++){
    EEPROM.write(i, 0);
  }

  EEPROM.write(CURRENT_COUNTER_SLOT_ADDRESS, RESERVED_BYTES);

  EEPROM.commit();
  int t2=millis();

  sprintf(buffer, "EEPROM deleted in %d milliseconds", t2 - t0);
  app->log(buffer);

  restServer.send(200, "text/plain", buffer);
}

void resetWIFI(){

  sprintf(buffer, "WIFI networks will be reset and board rebooted NOW");
  app->log(buffer);
  restServer.send(200, "text/plain", buffer);
  _resetWifi();
}

void readConfigFile(){
  Serial.println("mounting FS...");
  strcpy(server, "");

  if (SPIFFS.begin()) {
    Serial.println("mounted file system");
    if (SPIFFS.exists("/config.json")) {
      //file exists, reading and loading
      Serial.println("reading config file");
      File configFile = SPIFFS.open("/config.json", "r");
      if (configFile) {
        Serial.println("opened config file");
        size_t size = configFile.size();
        // Allocate a buffer to store contents of the file.
        std::unique_ptr<char[]> buf(new char[size + 1]);

        configFile.readBytes(buf.get(), size);
        buf[size] = '\0';
        DynamicJsonBuffer jsonBuffer;
        JsonObject& json = jsonBuffer.parseObject(buf.get());
        json.printTo(Serial);
        if (json.success()) {
          Serial.println("\nparsed json");
          const char* saved = json["server"];
          strlcpy(server, saved ? saved : "", sizeof(server));
        } else {
          Serial.println("failed to load json config");
        }
      }
    }
  } else {
    Serial.println("failed to mount FS");
  }
}

ICACHE_RAM_ATTR void resetButtonPushed() {

    char buffer[20];
    static int t0 = millis();
    static bool armed = false;
    
    if (millis() - t0 < 200){
       t0 = millis();
       return;
    }

    if (!armed && digitalRead(RESET_BUTTON) == 0){ // pressed
       t0 = millis();
       armed = true;
    }

    if (armed && millis() - t0 > 10000){
       armed = false;
       time_to_reset = true;
       return;
    }
    
    if (digitalRead(RESET_BUTTON) == 1){ //released too soon
       Serial.println("RESET not performed");      
       armed = false;
    }

}

// vera assisted: the SDK retries on its own; calling reconnect() every 30 s cut it off, and waiting here blocked
// the board for a minute. Now: leave it alone, and after two minutes without wifi restart the radio only.
#define WIFI_PATIENCE_MS (2UL * 60UL * 1000UL)
unsigned long wifiDownSince = 0;

void checkConnection()  {
    if (WiFi.status() == WL_CONNECTED) {
      wifiDownSince = 0;
    }
    else if (!wifiDownSince) {
      wifiDownSince = millis() ? millis() : 1;
      Serial.println("WiFi lost");
    }
    else if (millis() - wifiDownSince >= WIFI_PATIENCE_MS) {
      Serial.println("Restarting the radio");
      WiFi.mode(WIFI_OFF);
      delay(100);
      WiFi.mode(WIFI_STA);
      WiFi.begin();          // the network already stored
      wifiDownSince = millis();
    }

    if (WiFi.status() == WL_CONNECTED) {
      snprintf(app->IP, sizeof(app->IP), "%s", WiFi.localIP().toString().c_str());
    }
    else if (!app->getEpochSeconds() && millis() > RESTART_WITHOUT_TIME_MS) {
      Serial.println("No WiFi and no time since boot. Restarting");
      ESP.restart();
    }
}

void isTimeToReset(){
  if (time_to_reset){
    app->log("RESET button has been pressed for more than 10 seconds. Resetting WIFI and  EEPROM");
    resetEEPROM();
    _resetWifi();
  }
}

char* millis_to_human(unsigned long millis)
{
    char* buffer = new char[100];

    int seconds = millis/1000;

    int days = int(seconds/86400);
    seconds = seconds % 86400;
    int hours = int(seconds/3600);
    seconds = seconds % 3600;
    int minutes = int(seconds/60);
    seconds = seconds % 60;

    sprintf(buffer, "%d days, %d hours, %d minutes, %d seconds", days, hours, minutes, seconds);
    return buffer;
}

// Serving Hello world
void getHelloWord() {
    restServer.send(200, "text/json", "{\"name\": \"Hello world\"}");
}

void boardID() {
    sprintf(buffer, "%s\n", BOARD_ID);
    restServer.send(200, "text/plain", buffer);
}

void scan_networks() {

  char *buffer = new char[1024];
  int n = WiFi.scanNetworks();
  char *connected = NULL;
  buffer[0] = '\0';

  if (n == 0) {
    Serial.println("no networks found");
  } else {
    sprintf(buffer, "networks found:\n");
    for (int i = 0; i < n; ++i) {
      // Print SSID and RSSI for each network found

      if (WiFi.SSID(i) == WiFi.SSID()){
        connected = "*";
      } else {
        connected = " ";
      }
    
      snprintf(buffer + strlen(buffer), 1024 - strlen(buffer), "%d [%s] %-32s dBM %d (%d%%)\n", 
                                       i+1,
                                       connected, 
                                       WiFi.SSID(i).c_str(), 
                                       WiFi.RSSI(i), 
                                       dBmtoPercentage(WiFi.RSSI(i)));
    }
  }
  restServer.send(200, "text/plain", buffer);
  delete[] buffer; // vera assisted: it was never freed, 1 KB lost on every call
}

void get_readings() {
    sprintf(buffer, "%lu\n", pendingReadings());   // vera assisted
    restServer.send(200, "text/plain", buffer);
}

void wifi_signal() {
    sprintf(buffer, "%s [%d]\n", WiFi.SSID(), WiFi.RSSI());
    restServer.send(200, "text/plain", buffer);
}


void version() {
    sprintf(buffer, "%s\n", VERSION);
    restServer.send(200, "text/plain", buffer);
}

void uptime() {
    char *text = millis_to_human(millis());
    sprintf(buffer, "%s\n", text);
    delete[] text; // vera assisted: it was never freed, 100 bytes lost on every call
    restServer.send(200, "text/plain", buffer);
}

void boots() {
    sprintf(buffer, "%d\n", readBoots());
    restServer.send(200, "text/plain", buffer);
}

void reboot() {
    app->log("Board is going to reboot");
    restServer.send(200, "text/plain", "OK\n");
    delay(2000);
    ESP.restart();
}

void  restReadWarnings(){
    byte warnings = readWarnings();
    sprintf(buffer, "%d\n", warnings);
    restServer.send(200, "text/plain", buffer);
}

void clearWarnings(){
    removeWarnings();
    restServer.send(200, "text/plain", "OK\n");
}

int dBmtoPercentage(int dBm)
{
  int quality;
    if(dBm <= RSSI_MIN)
    {
        quality = 0;
    }
    else if(dBm >= RSSI_MAX)
    {  
        quality = 100;
    }
    else
    {
        quality = 2 * (dBm + 100);
   }

   return quality;
}

void help() {
    // this buffer is bigger 
    char *buffer = new char[1024];
    snprintf(buffer, 1024, "TLM (Tank Level Monitor) %s\n"
                    "----------------------------------------------------------------\n"
                    "\n"
                    "help: API help\n"
                    "config[?server=<ip>]: shows the configuration, sets the server\n" // vera assisted
                    "helloWorld: json payload test\n"
                    "boardID: gets board's ID\n"
                    "version: build version\n"
                    "uptime: gets uptime\n"
                    "boots: number of boots so long\n"
                    "resetBoots: resets number of boots to 0\n"
                    "readings: number of locally stored readings\n"
                    "reboot: reboots the board\n"
                    "resetEEPROM: clears all info in EEPROM, including local readings.\n"
                    "resetWIFI: deletes WIFI known networks\n"
                    "WIFISignal: WIFI RSSI\n"
                    "scanNetworks: info about WIFI networks\n"
                    "warnings: lists current active warnings\n"
                    "dumpEEPROM[?n=<positions_to_read>]: dumps EEPROM, n=10 if not specified\n"
                    "warnings/clear: clear current warnings\n\n", VERSION
            );
    restServer.send(200, "text/plain", buffer);
    delete[] buffer; // vera assisted: it was never freed, 1 KB lost on every call
}

// vera assisted: show the configuration and optionally change the server (/config?server=<ip>)
void config_endpoint() {
  String note = "";
  if (restServer.hasArg("server")) {
    String value = restServer.arg("server");
    IPAddress parsed;
    if (value.length() < sizeof(server) && parsed.fromString(value)) {
      strlcpy(server, value.c_str(), sizeof(server));
      sprintf(log_server, "http://%s:8888", server);
      sprintf(baseURL, "http://%s:8889", server);
      DynamicJsonBuffer jsonBuffer;
      JsonObject& json = jsonBuffer.createObject();
      json["server"] = server;
      File configFile = SPIFFS.open("/config.json", "w");
      if (configFile) {
        json.printTo(configFile);
        configFile.close();
        note = "server saved\n";
      } else {
        note = "server changed, but it could NOT be saved\n";
      }
    } else {
      restServer.send(400, "text/plain", "invalid IP address\n");
      return;
    }
  }
  String out = note;
  out += String("version: ") + VERSION + "\n";
  out += String("server: ") + server + "\n";
  out += String("app_server: ") + baseURL + "\n";
  out += String("log_server: ") + log_server + "\n";
  out += "ssid: " + WiFi.SSID() + "\n";
  out += "ip: " + WiFi.localIP().toString() + "\n";
  out += "rssi: " + String(WiFi.RSSI()) + "\n";
  restServer.send(200, "text/plain", out);
}

// Define routing
void restServerRouting() {
    restServer.on("/", HTTP_GET, []() {
        restServer.send(200, F("text/html"),
            F("Welcome to the REST Web Server"));
    });
    restServer.on(F("/help"), HTTP_GET, help);
    restServer.on(F("/config"), HTTP_GET, config_endpoint); // vera assisted
    restServer.on(F("/helloWorld"), HTTP_GET, getHelloWord);
    restServer.on(F("/boardID"), HTTP_GET, boardID);
    restServer.on(F("/version"), HTTP_GET, version);
    restServer.on(F("/uptime"), HTTP_GET, uptime);
    restServer.on(F("/boots"), HTTP_GET, boots);
    restServer.on(F("/resetBoots"), HTTP_GET, resetBoots);
    restServer.on(F("/reboot"), HTTP_GET, reboot);
    restServer.on(F("/readings"), HTTP_GET, get_readings);
    restServer.on(F("/resetEEPROM"), HTTP_GET, resetEEPROM);
    restServer.on(F("/resetWIFI"), HTTP_GET, resetWIFI);
    restServer.on(F("/WIFISignal"), HTTP_GET, wifi_signal);
    restServer.on(F("/scanNetworks"), HTTP_GET, scan_networks);
    restServer.on(F("/dumpEEPROM"), HTTP_GET, dumpEEPROM);
    restServer.on(F("/warnings"), HTTP_GET, restReadWarnings);
    restServer.on(F("/warnings/clear"), HTTP_GET, clearWarnings);
}

void handleNotFound() {
  String message = "File Not Found\n\n";
  message += "URI: ";
  message += restServer.uri();
  message += "\nMethod: ";
  message += (restServer.method() == HTTP_GET) ? "GET" : "POST";
  message += "\nArguments: ";
  message += restServer.args();
  message += "\n";
  for (uint8_t i = 0; i < restServer.args(); i++) {
    message += " " + restServer.argName(i) + ": " + restServer.arg(i) + "\n";
  }
  restServer.send(404, "text/plain", message);
}

unsigned short readBoots(){
    unsigned short boots;
    EEPROM.get(BOOTS_ADDRESS, boots);
    return boots;
}



void resetBoots(){
    unsigned short boots = 0;
    EEPROM.write(BOOTS_ADDRESS, boots);
    EEPROM.commit();
    restServer.send(200, "text/plain", "boots resetted\n");
}

int incBoots(){
  unsigned short boots = readBoots();
  boots ++;
  EEPROM.write(BOOTS_ADDRESS, boots);
  EEPROM.commit(); 
  return boots;
}

void setup() {

  app = new App(BOARD_ID, log_server);
  sensor = new SR04T_sensor(app);
  sensor->init();

  Serial.begin(115200); 

  /*
  app->wifiManager->resetSettings();
  Serial.println("Wifi reseted");
  delay(5000);
  return;
  */
  
  //set GPIO14 interrupt
  attachInterrupt(digitalPinToInterrupt(RESET_BUTTON), resetButtonPushed, CHANGE);

  initOLED();
  EEPROM.begin(EEPROM_SIZE);

  app->addTimer(30 * 1000, flushStoredData, "flushStoredData");
  app->addTimer(60 * 1000, registerNewReading, "registerNewReading");
  app->addTimer(1000, updateDisplay, "updateDisplay");
  app->addTimer(1000, isTimeToReset, "isTimeToReset");
  app->addTimer(30*1000, checkConnection, "checkConnection");

  readConfigFile();
  queueScan();   // vera assisted: after the file system is mounted
  WiFiManagerParameter pserver(SERVER_LABEL, "Server IP", server, 16);

  //set config save notify callback
  app->wifiManager->setSaveConfigCallback(saveConfigCallback);
  app->wifiManager->addParameter(&pserver);

  // Only one attempt: if it fails the loop starts anyway and checkConnection() keeps trying
  app->startWiFiManager();

  strcpy(server, pserver.getValue());

  sprintf(log_server, "http://%s:8888", server);
  sprintf(baseURL, "http://%s:8889", server);

  sprintf(buffer, "log_server is %s", log_server);
  Serial.println(buffer);
  sprintf(buffer, "app_server is %s", baseURL);
  Serial.println(buffer);

  //save the custom parameters to FS
  if (shouldSaveConfig) {
    Serial.println("saving config");
    DynamicJsonBuffer jsonBuffer;
    JsonObject& json = jsonBuffer.createObject();
    json["server"] = server;

    File configFile = SPIFFS.open("/config.json", "w");
    if (!configFile) {
      Serial.println("failed to open config file for writing");
    }

    json.printTo(Serial);
    json.printTo(configFile);
    configFile.close();
    //end save
  }

  ArduinoOTA.begin();

  // Set server routing
  restServerRouting();
  // Set not found response
  restServer.onNotFound(handleNotFound);
  // Start server
  restServer.begin();
  Serial.println("HTTP server started");

  unsigned short boots = incBoots();
  sprintf(buffer, "boot: %d", boots);
  Serial.println(buffer);
  app->log(buffer);

  delay(5000); // wait for sensor to settle
  registerNewReading();
}

void _resetWifi(){
  app->log("reset WIFI networks");
  app->wifiManager->resetSettings();
  ESP.restart();
}

void loop() {
  app->attendTimers();
  restServer.handleClient();
}

