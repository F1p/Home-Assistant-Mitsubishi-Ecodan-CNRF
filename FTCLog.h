#ifndef FTCLOG_h
#define FTCLOG_h

#include <Arduino.h>

// Debug output for code that runs in the FTC task.
// A telnet write blocks for up to 10 s when the client has gone away, so the FTC task must never touch the socket.
// It drops its text into this buffer instead (discarded when full) and loop() forwards it to telnet.
// One writer (the FTC task) and one reader (loop), which is what a FreeRTOS stream buffer needs to be safe without a lock.

#ifdef ESP32
#include <freertos/FreeRTOS.h>
#include <freertos/stream_buffer.h>

class FTCLogBuffer : public Print {
public:
  void begin(size_t Size) {
    if (Buffer == NULL) { Buffer = xStreamBufferCreate(Size, 1); }
  }
  size_t write(uint8_t c) override {
    return write(&c, 1);
  }
  size_t write(const uint8_t *Data, size_t Size) override {
    if (Buffer != NULL) { xStreamBufferSend(Buffer, Data, Size, 0); }  // 0 = never wait
    return Size;
  }
  size_t read(char *Data, size_t Size) {
    return (Buffer != NULL) ? xStreamBufferReceive(Buffer, Data, Size, 0) : 0;
  }

private:
  StreamBufferHandle_t Buffer = NULL;
};

extern FTCLogBuffer FTCLog;
#else
#include <ESPTelnet.h>
extern ESPTelnet TelnetServer;
#define FTCLog TelnetServer
#endif

#define FTC_PRINT(x) FTCLog.print(x)
#define FTC_PRINTLN(x) FTCLog.println(x)

#endif
