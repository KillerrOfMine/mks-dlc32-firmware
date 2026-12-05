#pragma once

#include <stdint.h>

namespace WebUI {
    // Porta do LightBurn: gravacao no SD e jog manual fora de uma transferencia.
    constexpr uint16_t SD_CAPTURE_PORT = 8023;
    bool sd_capture_begin();
    void sd_capture_end();
    void sd_capture_handle();
    void sd_capture_process_jog();
    void sd_capture_process_run();
    void sd_capture_request_cancel();
    void sd_capture_reply(const char* text);
}
