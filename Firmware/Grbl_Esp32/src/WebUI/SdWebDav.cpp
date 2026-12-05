#include "../Grbl.h"

#if defined(ENABLE_WIFI) && defined(ENABLE_SD_CARD)

#include "SdWebDav.h"
#include "../SDCard.h"
#include <esp_http_server.h>
#include <esp_system.h>
#include <time.h>

namespace WebUI {
    namespace {
        constexpr char methods[] = "OPTIONS, PROPFIND, GET, HEAD, PUT, MOVE, LOCK, UNLOCK, PROPPATCH, DELETE";
        constexpr char partial[] = "/.webdav-recv.tmp";
        constexpr size_t maxNameLength = 120;
        httpd_handle_t server = nullptr;
        constexpr uint32_t leaseMilliseconds = 300000;
        struct FileReservation {
            char path[maxNameLength + 2];
            char token[52];
            uint32_t lastUse;
            bool pending;
        };
        FileReservation reservations[4] {};

        // A tarefa HTTP executa os handlers em serie. Reservas vazias e
        // bloqueios ficam na memoria, nunca na lista executavel do cartao.
        FileReservation* reservation(const char* path, bool create = false) {
            FileReservation* available = nullptr;
            const uint32_t now = millis();
            for (auto& item : reservations) {
                if (item.path[0] && now - item.lastUse >= leaseMilliseconds) {
                    item = {};
                }
                if (item.path[0] && !strcasecmp(item.path, path)) {
                    return &item;
                }
                if (!item.path[0] && !available) {
                    available = &item;
                }
            }
            if (create && available) {
                strcpy(available->path, path);
                available->lastUse = now;
                return available;
            }
            return nullptr;
        }

        // Comparte somente trabalhos na raiz. Arquivos de configuracao do
        // firmware, credenciais e caminhos internos ficam fora do WebDAV.
        bool isJobName(const char* name) {
            const size_t length = strlen(name);
            if (!length || length > maxNameLength || name[0] == '.' || name[0] == ' ' || name[length - 1] == ' ') {
                return false;
            }
            for (const unsigned char* c = reinterpret_cast<const unsigned char*>(name); *c; ++c) {
                if (*c < 32 || *c == 127 || strchr("/\\:*?\"<>|", *c)) {
                    return false;
                }
            }
            const char* extension = strrchr(name, '.');
            return extension && (!strcasecmp(extension, ".gcode") || !strcasecmp(extension, ".gc") || !strcasecmp(extension, ".nc"));
        }

        int hexDigit(char c) {
            if (c >= '0' && c <= '9') {
                return c - '0';
            }
            if (c >= 'a' && c <= 'f') {
                return c - 'a' + 10;
            }
            if (c >= 'A' && c <= 'F') {
                return c - 'A' + 10;
            }
            return -1;
        }

        bool decodePath(const char* uri, char (&path)[maxNameLength + 2]) {
            if (*uri++ != '/') {
                return false;
            }
            size_t size = 1;
            path[0] = '/';
            while (*uri) {
                unsigned char c = *uri++;
                if (c == '%') {
                    if (!uri[0] || !uri[1]) {
                        return false;
                    }
                    const int high = hexDigit(uri[0]);
                    const int low = hexDigit(uri[1]);
                    if (high < 0 || low < 0) {
                        return false;
                    }
                    c = (high << 4) | low;
                    uri += 2;
                } else if (c == '#' || c == '?') {
                    return false;
                }
                if (!c || size == sizeof(path) - 1) {
                    return false;
                }
                path[size++] = c;
            }
            path[size] = '\0';
            return size == 1 || isJobName(path + 1);
        }

        bool hasHeader(httpd_req_t* request, const char* field, const char* value) {
            char actual[32];
            return httpd_req_get_hdr_value_str(request, field, actual, sizeof(actual)) == ESP_OK && !strcasecmp(actual, value);
        }

        esp_err_t reply(httpd_req_t* request, const char* status, const char* message = "") {
            httpd_resp_set_status(request, status);
            httpd_resp_set_type(request, "text/plain; charset=utf-8");
            httpd_resp_set_hdr(request, "Cache-Control", "no-store");
            return httpd_resp_sendstr(request, message);
        }

        esp_err_t options(httpd_req_t* request) {
            httpd_resp_set_hdr(request, "DAV", "1");
            httpd_resp_set_hdr(request, "Allow", methods);
            httpd_resp_set_hdr(request, "MS-Author-Via", "DAV");
            return reply(request, "200 OK");
        }

        esp_err_t cardUnavailable(httpd_req_t* request, SDState state) {
            return state == SDState::NotPresent ? reply(request, "503 Service Unavailable", "No SD card")
                                                : reply(request, "423 Locked", "SD card in use");
        }

        esp_err_t chunk(httpd_req_t* request, const String& text) {
            return httpd_resp_send_chunk(request, text.c_str(), text.length());
        }

        String urlName(const char* name) {
            static constexpr char hex[] = "0123456789ABCDEF";
            String encoded;
            for (const unsigned char* c = reinterpret_cast<const unsigned char*>(name); *c; ++c) {
                if ((*c >= 'a' && *c <= 'z') || (*c >= 'A' && *c <= 'Z') || (*c >= '0' && *c <= '9') || strchr("-_.~", *c)) {
                    encoded += static_cast<char>(*c);
                } else {
                    encoded += '%';
                    encoded += hex[*c >> 4];
                    encoded += hex[*c & 15];
                }
            }
            return encoded;
        }

        String xmlName(const char* name) {
            String escaped;
            for (; *name; ++name) {
                switch (*name) {
                    case '&': escaped += "&amp;"; break;
                    case '<': escaped += "&lt;"; break;
                    case '>': escaped += "&gt;"; break;
                    default: escaped += *name; break;
                }
            }
            return escaped;
        }

        void modifiedDate(File& file, char (&date)[40]) {
            const time_t stamp = file.getLastWrite();
            struct tm utc;
            strcpy(date, "Thu, 01 Jan 1970 00:00:00 GMT");
            if (stamp > 0 && gmtime_r(&stamp, &utc)) {
                char formatted[40];
                if (strftime(formatted, sizeof(formatted), "%a, %d %b %Y %H:%M:%S GMT", &utc)) {
                    strcpy(date, formatted);
                }
            }
        }

        esp_err_t propertyResponse(httpd_req_t* request, File& file, const char* name) {
            const bool folder = !*name;
            char date[40];
            modifiedDate(file, date);
            String response;
            response.reserve(512);
            response += "<D:response><D:href>/";
            response += urlName(name);
            response += "</D:href><D:propstat><D:prop><D:displayname>";
            response += folder ? String("DLC32") : xmlName(name);
            response += "</D:displayname><D:resourcetype>";
            if (folder) {
                response += "<D:collection/>";
            }
            response += "</D:resourcetype><D:getlastmodified>";
            response += date;
            response += "</D:getlastmodified>";
            if (!folder) {
                response += "<D:getcontentlength>";
                response += String(static_cast<unsigned long>(file.size()));
                response += "</D:getcontentlength><D:getcontenttype>application/octet-stream</D:getcontenttype>";
            }
            response += "</D:prop><D:status>HTTP/1.1 200 OK</D:status></D:propstat></D:response>";
            return chunk(request, response);
        }

        esp_err_t propfind(httpd_req_t* request, File& file, const char* name) {
            // A colecao e plana, portanto Depth infinito tem o mesmo efeito que Depth 1.
            const bool children = !*name && !hasHeader(request, "Depth", "0");
            httpd_resp_set_status(request, "207 Multi-Status");
            httpd_resp_set_type(request, "application/xml; charset=utf-8");
            httpd_resp_set_hdr(request, "Cache-Control", "no-store");
            if (chunk(request, "<?xml version=\"1.0\" encoding=\"utf-8\"?><D:multistatus xmlns:D=\"DAV:\">") != ESP_OK
                || propertyResponse(request, file, name) != ESP_OK) {
                return ESP_FAIL;
            }
            if (children) {
                for (File entry = file.openNextFile(); entry; entry = file.openNextFile()) {
                    const char* path = entry.name();
                    const char* basename = strrchr(path, '/');
                    basename = basename ? basename + 1 : path;
                    if (!entry.isDirectory() && isJobName(basename) && propertyResponse(request, entry, basename) != ESP_OK) {
                        return ESP_FAIL;
                    }
                    entry.close();
                }
            }
            return chunk(request, "</D:multistatus>") == ESP_OK ? httpd_resp_send_chunk(request, nullptr, 0) : ESP_FAIL;
        }

        bool sendAll(httpd_req_t* request, const char* data, size_t length) {
            while (length) {
                const int sent = httpd_send(request, data, length);
                if (sent <= 0) {
                    return false;
                }
                data += sent;
                length -= sent;
            }
            return true;
        }

        bool includesToken(httpd_req_t* request, const char* header, const FileReservation& item) {
            char value[384];
            if (httpd_req_get_hdr_value_str(request, header, value, sizeof(value)) != ESP_OK) {
                return false;
            }
            char wrapped[sizeof(item.token) + 3];
            snprintf(wrapped, sizeof(wrapped), "<%s>", item.token);
            return strstr(value, wrapped) != nullptr;
        }

        bool respectsLock(httpd_req_t* request, const FileReservation* item) {
            return !item || !item->token[0] || includesToken(request, "If", *item) || includesToken(request, "Lock-Token", *item);
        }

        bool readMetadata(httpd_req_t* request, char (&body)[1024]) {
            if (request->content_len >= sizeof(body)) {
                return false;
            }
            size_t offset = 0;
            while (offset < request->content_len) {
                const int count = httpd_req_recv(request, body + offset, request->content_len - offset);
                if (count <= 0) {
                    return false;
                }
                offset += count;
            }
            body[offset] = '\0';
            return true;
        }

        esp_err_t lockFile(httpd_req_t* request, const char* path, bool exists) {
            auto* item = reservation(path);
            if (!respectsLock(request, item)) {
                return reply(request, "423 Locked");
            }
            char body[1024];
            if (!readMetadata(request, body)) {
                return reply(request, "400 Bad Request", "Invalid lock request");
            }
            if (request->content_len && (!strstr(body, "exclusive") || !strstr(body, "write"))) {
                return reply(request, "400 Bad Request", "Only exclusive write locks are supported");
            }
            if (!request->content_len && (!item || !item->token[0])) {
                return reply(request, "412 Precondition Failed");
            }

            const bool newResource = !exists && (!item || !item->pending);
            if (!item) {
                item = reservation(path, true);
            }
            if (!item) {
                return reply(request, "503 Service Unavailable", "Too many open reservations");
            }
            if (!item->token[0]) {
                snprintf(item->token, sizeof(item->token), "opaquelocktoken:%08lx%08lx%08lx%08lx",
                         static_cast<unsigned long>(esp_random()), static_cast<unsigned long>(esp_random()),
                         static_cast<unsigned long>(esp_random()), static_cast<unsigned long>(esp_random()));
            }
            item->pending = !exists;
            item->lastUse = millis();
            String token = "<";
            token += item->token;
            token += '>';
            httpd_resp_set_hdr(request, "Lock-Token", token.c_str());
            httpd_resp_set_type(request, "application/xml; charset=utf-8");
            httpd_resp_set_status(request, newResource ? "201 Created" : "200 OK");
            String xml = "<?xml version=\"1.0\" encoding=\"utf-8\"?><D:prop xmlns:D=\"DAV:\"><D:lockdiscovery>"
                         "<D:activelock><D:locktype><D:write/></D:locktype><D:lockscope><D:exclusive/></D:lockscope>"
                         "<D:depth>0</D:depth><D:timeout>Second-300</D:timeout><D:locktoken><D:href>";
            xml += item->token;
            xml += "</D:href></D:locktoken><D:lockroot><D:href>/";
            xml += urlName(path + 1);
            xml += "</D:href></D:lockroot></D:activelock></D:lockdiscovery></D:prop>";
            return httpd_resp_send(request, xml.c_str(), xml.length());
        }

        esp_err_t preserveMetadata(httpd_req_t* request, const char* path, const FileReservation* item) {
            if (!respectsLock(request, item)) {
                return reply(request, "423 Locked");
            }
            char metadata[1024];
            if (!readMetadata(request, metadata)) {
                return reply(request, "400 Bad Request");
            }
            constexpr const char* windowsProperties[] = {
                "Win32CreationTime", "Win32LastAccessTime", "Win32LastModifiedTime", "Win32FileAttributes"
            };
            String properties;
            for (const char* name : windowsProperties) {
                if (strstr(metadata, name)) {
                    properties += "<Z:";
                    properties += name;
                    properties += "/>";
                }
            }
            if (!properties.length()) {
                return reply(request, "403 Forbidden");
            }
            // O FAT do controlador mantem seus proprios atributos e datas.
            // O 207 informa o resultado por propriedade que o Explorer pediu.
            httpd_resp_set_status(request, "207 Multi-Status");
            httpd_resp_set_type(request, "application/xml; charset=utf-8");
            String xml = "<?xml version=\"1.0\" encoding=\"utf-8\"?>"
                         "<D:multistatus xmlns:D=\"DAV:\" xmlns:Z=\"urn:schemas-microsoft-com:\">"
                         "<D:response><D:href>/";
            xml += urlName(path + 1);
            xml += "</D:href><D:propstat><D:prop>";
            xml += properties;
            xml += "</D:prop><D:status>HTTP/1.1 403 Forbidden</D:status></D:propstat></D:response></D:multistatus>";
            return httpd_resp_send(request, xml.c_str(), xml.length());
        }

        esp_err_t download(httpd_req_t* request, File& file) {
            char header[256];
            char date[40];
            modifiedDate(file, date);
            const size_t length = file.size();
            const int size = snprintf(header, sizeof(header),
                                      "HTTP/1.1 200 OK\r\nContent-Type: application/octet-stream\r\n"
                                      "Content-Length: %lu\r\nLast-Modified: %s\r\nCache-Control: no-store\r\nConnection: close\r\n\r\n",
                                      static_cast<unsigned long>(length), date);
            if (size <= 0 || static_cast<size_t>(size) >= sizeof(header) || !sendAll(request, header, size)) {
                return ESP_FAIL;
            }
            if (request->method == HTTP_HEAD) {
                return ESP_OK;
            }
            uint8_t buffer[1024];
            size_t remaining = length;
            while (remaining) {
                const size_t bytes = file.read(buffer, std::min(remaining, sizeof(buffer)));
                if (!bytes || !sendAll(request, reinterpret_cast<const char*>(buffer), bytes)) {
                    return ESP_FAIL;
                }
                remaining -= bytes;
            }
            return ESP_OK;
        }

        esp_err_t upload(httpd_req_t* request, const char* path) {
            auto* item = reservation(path);
            if (!respectsLock(request, item)) {
                return reply(request, "423 Locked");
            }
            if (SD.exists(path)) {
                return reply(request, "412 Precondition Failed", "Choose a new filename");
            }
            if (httpd_req_get_hdr_value_len(request, "Transfer-Encoding")) {
                return reply(request, "501 Not Implemented", "Content-Length upload required");
            }
            const bool wasPending = item && item->pending;
            if (!request->content_len) {
                // O Explorer cria primeiro um arquivo de tamanho zero e so
                // envia o conteudo depois do LOCK.
                if (!item) {
                    item = reservation(path, true);
                }
                if (!item) {
                    return reply(request, "503 Service Unavailable", "Too many open reservations");
                }
                item->pending = true;
                item->lastUse = millis();
                return reply(request, wasPending ? "204 No Content" : "201 Created");
            }
            if (SD.exists(partial) && !SD.remove(partial)) {
                return reply(request, "507 Insufficient Storage");
            }
            File file = SD.open(partial, FILE_WRITE);
            if (!file) {
                return reply(request, "507 Insufficient Storage");
            }
            if (hasHeader(request, "Expect", "100-continue")) {
                constexpr char ready[] = "HTTP/1.1 100 Continue\r\n\r\n";
                if (!sendAll(request, ready, sizeof(ready) - 1)) {
                    file.close();
                    SD.remove(partial);
                    return ESP_FAIL;
                }
            }
            char buffer[1024];
            size_t remaining = request->content_len;
            while (remaining) {
                const int count = httpd_req_recv(request, buffer, std::min(remaining, sizeof(buffer)));
                if (count <= 0 || file.write(reinterpret_cast<const uint8_t*>(buffer), count) != static_cast<size_t>(count)) {
                    file.close();
                    SD.remove(partial);
                    return count <= 0 ? ESP_FAIL : reply(request, "507 Insufficient Storage");
                }
                remaining -= count;
            }
            file.flush();
            file.close();
            File check = SD.open(partial);
            const bool complete = check && check.size() == request->content_len;
            check.close();
            if (!complete || SD.exists(path) || !SD.rename(partial, path)) {
                SD.remove(partial);
                return reply(request, "507 Insufficient Storage", "Could not publish file");
            }
            if (item) {
                item->pending = false;
                item->lastUse = millis();
                if (!item->token[0]) {
                    *item = {};
                }
            }
            return reply(request, wasPending ? "204 No Content" : "201 Created");
        }

        esp_err_t moveFile(httpd_req_t* request, const char* source) {
            char destination[480];
            if (httpd_req_get_hdr_value_str(request, "Destination", destination, sizeof(destination)) != ESP_OK) {
                return reply(request, "400 Bad Request", "Missing Destination header");
            }
            const char* path = destination;
            if (*path != '/') {
                char host[96];
                if (strncasecmp(path, "http://", 7) || httpd_req_get_hdr_value_str(request, "Host", host, sizeof(host)) != ESP_OK) {
                    return reply(request, "400 Bad Request");
                }
                const char* authority = path + 7;
                path = strchr(authority, '/');
                if (!path || static_cast<size_t>(path - authority) != strlen(host) || strncasecmp(authority, host, path - authority)) {
                    return reply(request, "502 Bad Gateway", "Destination is outside this share");
                }
            }
            char target[maxNameLength + 2];
            if (!decodePath(path, target) || !target[1]) {
                return reply(request, "403 Forbidden", "Destination must be a G-code filename");
            }
            const auto* sourceReservation = reservation(source);
            if ((sourceReservation && sourceReservation->token[0]) || reservation(target)) {
                return reply(request, "423 Locked");
            }
            if (SD.exists(target)) {
                return reply(request, "412 Precondition Failed", "Choose a new filename");
            }
            return SD.rename(source, target) ? reply(request, "201 Created") : reply(request, "500 Internal Server Error");
        }

        esp_err_t trashFile(httpd_req_t* request, const char* path, FileReservation* item) {
            constexpr char trashRoot[] = "/.webdav-trash";
            File trash = SD.open(trashRoot);
            if (trash) {
                const bool directory = trash.isDirectory();
                trash.close();
                if (!directory) {
                    return reply(request, "409 Conflict", "Trash path is not a folder");
                }
            } else if (!SD.mkdir(trashRoot)) {
                return reply(request, "507 Insufficient Storage", "Cannot create trash folder");
            }

            char folder[40];
            bool created = false;
            for (unsigned attempt = 0; attempt < 8; ++attempt) {
                snprintf(folder, sizeof(folder), "%s/%08lx", trashRoot, static_cast<unsigned long>(esp_random()));
                if (!SD.exists(folder)) {
                    created = SD.mkdir(folder);
                    break;
                }
            }
            if (!created) {
                return reply(request, "507 Insufficient Storage", "Cannot create trash entry");
            }

            // Os arquivos arquivados usam extensoes que a TS35 nao executa.
            // O nome original fica salvo para restauracao direta pelo cartao.
            char metadata[56];
            char archived[56];
            snprintf(metadata, sizeof(metadata), "%s/nome.txt", folder);
            snprintf(archived, sizeof(archived), "%s/arquivo.bak", folder);
            const size_t nameSize = strlen(path + 1);
            File originalName = SD.open(metadata, FILE_WRITE);
            const bool wroteName = originalName && originalName.print(path + 1) == nameSize;
            originalName.flush();
            originalName.close();
            File check = SD.open(metadata);
            const bool nameSaved = wroteName && check && check.size() == nameSize;
            check.close();
            if (!nameSaved || !SD.rename(path, archived)) {
                SD.remove(metadata);
                SD.rmdir(folder);
                return reply(request, "507 Insufficient Storage", "Could not move job to trash");
            }
            if (item) {
                *item = {};
            }
            return reply(request, "204 No Content");
        }

        esp_err_t serve(httpd_req_t* request) {
            if (request->method == HTTP_OPTIONS) {
                return options(request);
            }
            char path[maxNameLength + 2];
            if (!decodePath(request->uri, path)) {
                return reply(request, "404 Not Found");
            }
            if (!path[1] && request->method != HTTP_PROPFIND) {
                if (request->method == HTTP_GET) {
                    return reply(request, "200 OK", "DLC32 WebDAV - G-code files on microSD");
                }
                return reply(request, request->method == HTTP_HEAD ? "200 OK" : "405 Method Not Allowed");
            }

            auto* item = reservation(path);
            if (request->method == HTTP_UNLOCK) {
                if (!item || !item->token[0] || !includesToken(request, "Lock-Token", *item)) {
                    return reply(request, "409 Conflict");
                }
                *item = {};
                return reply(request, "204 No Content");
            }
            if (request->method == HTTP_DELETE) {
                if (!respectsLock(request, item)) {
                    return reply(request, "423 Locked");
                }
                if (item && item->pending) {
                    *item = {};
                    return reply(request, "204 No Content");
                }
            }

            SDCardAccess card(request->method == HTTP_PROPFIND ? SDState::BusyParsing : SDState::BusyUploading);
            if (!card) {
                return cardUnavailable(request, card.status());
            }
            if (request->method == HTTP_PUT) {
                return upload(request, path);
            }
            File file = SD.open(path);
            if (request->method == HTTP_LOCK) {
                if (file && file.isDirectory()) {
                    return reply(request, "403 Forbidden");
                }
                const bool exists = static_cast<bool>(file);
                file.close();
                return lockFile(request, path, exists);
            }
            const bool pending = item && item->pending;
            if ((!file && !pending) || (file && file.isDirectory() != !path[1])) {
                return reply(request, "404 Not Found");
            }
            if (request->method == HTTP_DELETE) {
                file.close();
                return trashFile(request, path, item);
            }
            if (request->method == HTTP_PROPPATCH) {
                return preserveMetadata(request, path, item);
            }
            if (request->method == HTTP_MOVE) {
                if (pending) {
                    return reply(request, "423 Locked");
                }
                file.close();
                return moveFile(request, path);
            }
            if (request->method == HTTP_PROPFIND) {
                return propfind(request, file, path + 1);
            }
            return download(request, file);
        }

        esp_err_t handle(httpd_req_t* request) {
            // O Explorer mantem varias conexoes ociosas. Cada resposta desta
            // porta encerra a sessao para deixar sockets livres para o GRBL.
            httpd_resp_set_hdr(request, "Connection", "close");
            const auto result = serve(request);
            if (result != ESP_OK) {
                return result;
            }
            return httpd_sess_trigger_close(request->handle, httpd_req_to_sockfd(request));
        }
    }

    bool sd_webdav_begin() {
        httpd_config_t config = HTTPD_DEFAULT_CONFIG();
        config.server_port = SD_WEBDAV_PORT;
        config.uri_match_fn = httpd_uri_match_wildcard;
        config.max_uri_handlers = 10;
        config.max_open_sockets = 2;
        config.lru_purge_enable = true;
        config.stack_size = 16384;  // FAT mount and HTTP response formatting share this task stack.
        config.recv_wait_timeout = 3;
        config.send_wait_timeout = 3;
        if (httpd_start(&server, &config) != ESP_OK) {
            server = nullptr;
            return false;
        }
        for (const auto method : { HTTP_OPTIONS, HTTP_PROPFIND, HTTP_GET, HTTP_HEAD, HTTP_PUT, HTTP_MOVE,
                                   HTTP_LOCK, HTTP_UNLOCK, HTTP_PROPPATCH, HTTP_DELETE }) {
            const httpd_uri_t route = { "/*", method, handle, nullptr };
            if (httpd_register_uri_handler(server, &route) != ESP_OK) {
                sd_webdav_end();
                return false;
            }
        }
        return true;
    }

    void sd_webdav_end() {
        if (server) {
            httpd_stop(server);
            server = nullptr;
        }
    }
}
#endif

