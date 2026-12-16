// ==========================================
// FTC SERIAL TASK
// ==========================================
// The FTC raises J0 when the bridge stops talking to it. Everything that uses the two UARTs runs here, in its own FreeRTOS
// task above loop() priority, so WiFi, DNS, MQTT, TLS, telnet and the web portal can block loop() without the FTC noticing.
//
// Rules for anything called from FTCService():
//  - No network, no file system, no DEBUG_PRINT (telnet). Use FTC_PRINT / FTC_PRINTLN.
//  - Only this task calls into HeatPump and MELCloud or uses their serial ports. loop() may only read HeatPump.Status.
//  - loop() passes data in through RCTemp[] and unitSettings.Quantity. The flags below tell loop() to publish.

volatile bool FTCReportPending = false;     // A read cycle finished: loop() publishes Report()
volatile bool FTCWritePending = false;      // A write was accepted: loop() publishes everything
volatile unsigned long FTCMaxGap = 0;       // Longest time between two valid FTC replies since boot (ms)
bool FTCTaskRunning = false;                // false = no task (ESP8266), loop() has to call FTCService()

// Survives a software restart (OTA, portal save, the 5 minute WiFi restart) but not a power cut
#define FTC_RETAINED_MAGIC 0xC04F0001
struct FTCRetainedData {
  uint32_t Magic;
  float RCInput[8];     // Last room temperatures, so a restart does not tell the FTC that every room is at 18C
  uint32_t ProxyPins;   // The pins the FTC last replied on, so a restart does not have to search for them
};
#ifdef ESP32
RTC_NOINIT_ATTR FTCRetainedData FTCRetained;
#else
FTCRetainedData FTCRetained;
#endif

// Single entry point for a new room temperature (MQTT, webhook, Heatmiser)
void SetRoomTemperature(int Index, float Value) {
  if (Index < 0 || Index > 7) { return; }
  if (!(Value >= 0.0f && Value <= 63.5f)) { return; }  // Sent to the FTC as one byte ((Value * 2) + 128). Also rejects NaN
  RCInput[Index] = Value;
  RCTemp[Index] = roundToNearestHalf(Value);
  FTCRetained.RCInput[Index] = Value;
}

void RestoreRetainedData(void) {
  bool Valid = (FTCRetained.Magic == FTC_RETAINED_MAGIC);
  for (int i = 0; i < 8; i++) {
    float Value = FTCRetained.RCInput[i];
    if (!Valid || !(Value >= 0.0f && Value <= 63.5f)) { Value = 18.0f; }
    SetRoomTemperature(i, Value);
  }
  if (!Valid) { FTCRetained.ProxyPins = 0; }
  FTCRetained.Magic = FTC_RETAINED_MAGIC;
}

// -- Link supervision -- //
const uint8_t FTC_MISSES_WHILE_SEARCHING = 2;  // No reply on these pins yet: try the other ones after 4 s
const uint8_t FTC_MISSES_ONCE_PROVEN = 60;     // These pins have worked: stay on them for 2 min, each swap is silence on the right pins
uint8_t FTCMissCount = 0;
bool FTCLinkProven = false;

void FTCOpenPort(bool Cable) {
#ifdef ARDUINO_M5STACK_ATOMS3
  if (!Cable) {
    FTC_PRINTLN("Trying to connect via Proxy Circuit Board");
    HEATPUMP_STREAM.begin(SERIAL_BAUD, SERIAL_CONFIG, FTCProxy_RxPin, FTCProxy_TxPin);  // Rx, Tx
  } else
#endif
  {
    FTC_PRINTLN("Trying to connect via Cable");
    HEATPUMP_STREAM.begin(SERIAL_BAUD, SERIAL_CONFIG, FTCCable_RxPin, FTCCable_TxPin);  // Rx, Tx
  }
  CableConnected = Cable;
  HeatPump.SetStream(&HEATPUMP_STREAM);
}

void HeatPumpKeepAlive(void) {
  if (!HeatPump.HeatPumpConnected()) {
    FTC_PRINTLN("Heat Pump Disconnected");
    if (FTCMissCount < 255) { FTCMissCount++; }
#ifdef ARDUINO_M5STACK_ATOMS3
    if (FTCMissCount >= (FTCLinkProven ? FTC_MISSES_ONCE_PROVEN : FTC_MISSES_WHILE_SEARCHING)) {
      FTCMissCount = 0;
      FTCLinkProven = false;
      FTCOpenPort(!CableConnected);
    }
#endif
  } else {
    FTCMissCount = 0;
    FTCLinkProven = true;
    FTCRetained.ProxyPins = CableConnected ? 0 : 1;
  }
  ftcpreviousMillis = millis();
  HeatPump.TriggerStatusStateMachine();
}

void HeatPumpQueryStateEngine(void) {
  if (cmd_queue_length == 0) {      // If there is no commands awaiting written
    HeatPump.StatusStateMachine();  // Full Read trigged by CurrentMessage
  }

  // Call Once Full Update is complete
  if (HeatPump.UpdateComplete()) {
    FTC_PRINTLN(F("FTC Update Complete"));
    FTCLoopSpeed = millis() - ftcpreviousMillis;  // Loop Speed End
    FTCReportPending = true;
  }
}

void HeatPumpWriteStateEngine(void) {
  HeatPump.WriteStateMachine();  // Full Read trigged by CurrentMessage
}

void MELCloudQueryReplyEngine(void) {
  if (MELCloud.Status.ReplyNow) {
    if (MELCloud.Status.ActiveMessage == SET_DHW || MELCloud.Status.ActiveMessage == SET_HOL || MELCloud.Status.ActiveMessage == SET_TEMP) {  // The write commands
      if (!BlockWriteFromMELCloud) { HeatPump.WriteMELCloudCMD(MELCloud.Status.ActiveMessage); }
    }
    MELCloud.ReplyStatus(MELCloud.Status.ActiveMessage);  // Reply with the OK Message to MELCloud
    MELCloud.Status.ReplyNow = false;
  } else if (MELCloud.Status.ConnectRequest) {
    MELCloud.Connect();  // Reply to the connect request
    MELCloud.Status.ConnectRequest = false;
  }
}

// -- Heat Pump Write Command Handler -- //
void FTCWriteHandler(void) {
  bool Accepted = HeatPump.Status.Write_To_Ecodan_OK && WriteInProgress;
  bool GivenUp = WriteInProgress && (CurrentWriteAttempt > 10);

  if (Accepted || GivenUp) {
    if (Accepted) {
      FTC_PRINTLN(F("Write OK!"));
      HeatPump.Status.Write_To_Ecodan_OK = false;  // Set back to false
      WriteInProgress = false;                     // Set back to false
      FTCWritePending = true;                      // loop() publishes the update to the MQTT Topics
    }
    if (cmd_queue_length > cmd_queue_position) {
      cmd_queue_position++;  // Increment the position
    } else {
      cmd_queue_position = 1;  // All commands written (or skipped), reset
      cmd_queue_length = 0;
      PostWriteTrigger = true;  // Allows a number of seconds to pass, then restarts read operation
      postwrpreviousMillis = millis();
    }
    CurrentWriteAttempt = 0;
  }

  // -- Read Operation Restart -- //
  if ((PostWriteTrigger) && (millis() - postwrpreviousMillis >= 3000)) {
    FTC_PRINTLN(F("Restarting Read Operations"));
    PostWriteTrigger = false;
  }
}

void FTCGapMonitor(void) {
  static bool WasConnected = false;
  static unsigned long LastReply = 0;
  bool Connected = HeatPump.HeatPumpConnected();
  if (Connected && !WasConnected) {  // A valid reply has just arrived
    unsigned long Now = millis();
    if (LastReply != 0 && Now - LastReply > FTCMaxGap) { FTCMaxGap = Now - LastReply; }
    LastReply = Now;
  }
  WasConnected = Connected;
}

TimerCallBack FTCQueryTimer(1000, HeatPumpQueryStateEngine);  // Set to 400ms (Safe), 320-350ms best time between messages
TimerCallBack FTCKeepAliveTimer(2000, HeatPumpKeepAlive);     // Period of the FTC poll
TimerCallBack FTCWriteTimer(1000, HeatPumpWriteStateEngine);  // Set to 500ms (Safe), 320-350ms best time between messages

// One pass of all serial work
void FTCService(void) {
  ControllerQTY = unitSettings.Quantity;
  FTCQueryTimer.Process();
  FTCKeepAliveTimer.Process();
  FTCWriteTimer.Process();
  MELCloudQueryReplyEngine();
  HeatPump.Process();
  FTCGapMonitor();
  MELCloud.Process();
  FTCWriteHandler();
}

void FTCBegin(void) {
  MEL_STREAM.begin(SERIAL_BAUD, SERIAL_CONFIG, MEL_RxPin, MEL_TxPin);  // Rx, Tx
  MELCloud.SetStream(&MEL_STREAM);
  FTCOpenPort(FTCRetained.ProxyPins == 0);
  HeatPumpKeepAlive();  // First request straight away
  FTCMissCount = 0;     // The FTC has not had time to answer yet
}

#ifdef ESP32
void FTCTask(void *Parameter) {
  FTCBegin();
  for (;;) {
    FTCService();
    vTaskDelay(pdMS_TO_TICKS(5));  // 1 byte takes 4.6ms at 2400 baud
  }
}
#endif

// Call once from setup(), after the config has been read and before anything that can block on the network
void FTCStart(void) {
  ControllerQTY = unitSettings.Quantity;  // Must be set before the first message, otherwise the FTC is told there are no controllers
  RestoreRetainedData();
#ifdef ESP32
  FTCLog.begin(2048);
  // loop() is priority 1 on this core, WiFi and TCP/IP run on the other one
  FTCTaskRunning = (xTaskCreatePinnedToCore(FTCTask, "FTCTask", 4096, NULL, 5, NULL, ARDUINO_RUNNING_CORE) == pdPASS);
#endif
  if (!FTCTaskRunning) { FTCBegin(); }
}

// Forward the debug text of the FTC task to telnet. Runs in loop(), so a dead telnet client can only hold loop()
void FTCLogToTelnet(void) {
#ifdef ESP32
  char Text[257];
  size_t Length = FTCLog.read(Text, sizeof(Text) - 1);
  if (Length > 0) {
    Text[Length] = 0;
    DEBUG_PRINT(Text);
  }
#endif
}
