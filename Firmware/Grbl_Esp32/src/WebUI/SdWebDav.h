#pragma once
#include <stdint.h>

namespace WebUI {
    constexpr uint16_t SD_WEBDAV_PORT = 8081;
    bool sd_webdav_begin();
    void sd_webdav_end();
}
