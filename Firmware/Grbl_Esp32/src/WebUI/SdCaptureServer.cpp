#include "../Grbl.h"

#if defined(ENABLE_WIFI) && defined(ENABLE_SD_CARD)

#include "../SDCard.h"
#include "../mks/MKS_LVGL.h"
#include "SdCaptureServer.h"
#include <WiFi.h>
#include <atomic>
#include <cmath>
#include <freertos/semphr.h>

namespace WebUI {
    namespace {
        constexpr char beginCommand[] = "$SD/CaptureBegin";
        constexpr char endCommand[] = "$SD/CaptureEnd";
        constexpr char runCommand[] = "$SD/CaptureRun";
        constexpr char partialPath[] = "/LB-RECV.tmp";
        constexpr uint32_t idleTimeoutMs = 15000;
        constexpr size_t maxLineLength = 254; // readFileLine() receives a 255-byte buffer.
        constexpr size_t maxJogLength = 127;  // Limite de jog_set().
        constexpr uint32_t jogPrefixTimeoutMs = 2000;

        WiFiServer listener(SD_CAPTURE_PORT, 1);
        WiFiClient client;
        File job;
        SemaphoreHandle_t lock = xSemaphoreCreateRecursiveMutex();
        uint32_t lastJobData;
        uint32_t capturedBytes;
        unsigned nextJob = 1;
        char path[24];
        char line[maxLineLength + 2]; // G-code, LF, NUL.
        size_t lineLength;
        bool previousCR;
        bool sdOwned;
        bool paused;
        bool discardLine;
        bool finished;
        bool captureFailed;
        bool jogExecuting;
        bool manualJog;
        uint32_t connectionId;
        char jogLine[maxJogLength + 1];
        const char* jogUnits;
        bool relativeJogPrefix;
        uint32_t lastJogPrefix;
        std::atomic<bool> jogPending { false };
        std::atomic<bool> runPending { false };
        std::atomic<bool> cancelRequested { false };

        void releaseCard() {
            job.close();
            if (sdOwned) {
                release_sd_state(SDState::BusyUploading);
            }
            sdOwned = false;
            paused = false;
        }

        void discardJob() {
            if (sdOwned) {
                job.close();
                SD.remove(partialPath);
                releaseCard();
            }
        }

        void stopCapture() {
            jogUnits = nullptr;
            jogPending.store(false);
            runPending.store(false);
            manualJog = false;
            if (sdOwned) {
                discardJob();
                sd_capture_reply("[MSG:SD: gravacao cancelada; arquivo parcial descartado]\r\n");
            }
            lineLength = 0;
            previousCR = false;
            discardLine = false;
            finished = false;
            captureFailed = false;
        }

        void closeClient() {
            // Descarta jog pendente. Se o cliente caiu durante seu jog, pede a parada ao GRBL.
            jogPending.store(false);
            jogUnits = nullptr;
            runPending.store(false);
            if (manualJog || jogExecuting) {
                execute_realtime_command(Cmd::JogCancel, CLIENT_SD_CAPTURE);
            }
            manualJog = false;
            ++connectionId;
            discardJob();
            client.stop();
            lineLength = 0;
            previousCR = false;
            discardLine = false;
            finished = false;
            captureFailed = false;
        }

        void reject(const char* reason) {
            if (sdOwned) {
                captureFailed = true;
            }
            discardJob();
            grbl_sendf(CLIENT_SD_CAPTURE, "[MSG:SD: %s]\r\nerror:1\r\n", reason);
        }

        bool isSetupCommand(const char* text) {
            // O LightBurn pode agrupar a preparacao em um bloco, como G21 G54.
            // O bloco inteiro precisa conter apenas palavras da lista; nada e executado.
            text += strspn(text, " \t");
            if (strncasecmp(text, "$X", 2) == 0) {
                return text[2 + strspn(text + 2, " \t")] == '\0';
            }
            constexpr const char* setup[] = {
                "G0", "G00", "G1", "G01", "G17", "G20", "G21", "G40", "G54",
                "G80", "G90", "G91", "G94", "M2", "M5", "M9", "M30", "S0"
            };
            while (*text) {
                if (*text == ';') {
                    return true;
                }
                if (*text == '(') {
                    const char* end = strchr(text + 1, ')');
                    if (!end) {
                        return false;
                    }
                    text = end + 1;
                } else {
                    const size_t length = 1 + strspn(text + 1, "0123456789");
                    bool recognized = false;
                    for (const char* word : setup) {
                        if (strlen(word) == length && strncasecmp(text, word, length) == 0) {
                            recognized = true;
                            break;
                        }
                    }
                    if (!recognized) {
                        return false;
                    }
                    text += length;
                }
                text += strspn(text, " \t");
            }
            return true;
        }

        void startJob() {
            jogUnits = nullptr;
            captureFailed = true;
            if (sdOwned || runPending.load() || jogPending.load() || jogExecuting || sys.state != State::Idle || sys_rt_exec_state.bit.reset || sys.abort ||
                claim_sd_state(SDState::BusyUploading) != SDState::Idle) {
                reject("cartao ou controlador ocupado");
                return;
            }
            sdOwned = true;
            capturedBytes = 0;
            if (SD.exists(partialPath) && !SD.remove(partialPath)) {
                reject("arquivo temporario indisponivel");
                return;
            }
            do {
                if (nextJob > 99999) {
                    reject("sem nomes disponiveis");
                    return;
                }
                snprintf(path, sizeof(path), "/LB-%05u.gcode", nextJob++);
            } while (SD.exists(path));

            job = SD.open(partialPath, FILE_WRITE);
            if (!job) {
                reject("falha ao abrir arquivo");
                return;
            }
            finished = false;
            captureFailed = false;
            lastJobData = millis();
            // O LightBurn recebe o primeiro OK somente depois que o cartao abre o arquivo.
            grbl_sendf(CLIENT_SD_CAPTURE, "[MSG:SD: gravacao iniciada %s]\r\nok\r\n", path);
        }

        void finishJob(bool run) {
            if (finished && !sdOwned) {
                grbl_sendf(CLIENT_SD_CAPTURE, "[MSG:SD: arquivo pronto %s]\r\nok\r\n", path);
                return;
            }
            if (!sdOwned || !job || !capturedBytes) {
                reject("transferencia vazia ou interrompida");
                return;
            }
            // Preserve o G-code recebido. Garante desligamento ao final do arquivo
            // mesmo que o LightBurn acrescente M5 depois do script de encerramento.
            if (job.print("M5\n") != 3) {
                reject("falha ao gravar o final do arquivo");
                return;
            }
            capturedBytes += 3;
            job.flush();
            job.close();
            File verification = SD.open(partialPath, FILE_READ);
            const bool complete = verification && verification.size() == capturedBytes;
            verification.close();
            if (cancelRequested.exchange(false)) {
                stopCapture();
                return;
            }
            if (!complete || SD.exists(path) || !SD.rename(partialPath, path)) {
                reject("falha ao confirmar o arquivo");
                return;
            }
            releaseCard();
            finished = true;
            grbl_sendf(CLIENT_SD_CAPTURE, "[MSG:SD: arquivo pronto %s (%lu bytes)]\r\n",
                       path, static_cast<unsigned long>(capturedBytes));
            if (run) {
                // O GRBL abre o arquivo confirmado em sua propria tarefa e so entao confirma o comando.
                runPending.store(true);
            } else {
                sd_capture_reply("ok\r\n");
            }
        }

        void queueJog(const char* command) {
            if (captureFailed || runPending.load() || jogPending.load() || jogExecuting || sys.state != State::Idle ||
                sys_rt_exec_state.bit.reset || sys.abort || get_sd_state(false) >= SDState::Busy) {
                grbl_sendf(CLIENT_SD_CAPTURE, "error:%u\r\n", static_cast<unsigned>(Error::AnotherInterfaceBusy));
            } else if (strlen(command) > maxJogLength) {
                grbl_sendf(CLIENT_SD_CAPTURE, "error:%u\r\n", static_cast<unsigned>(Error::Overflow));
            } else {
                strcpy(jogLine, command);
                jogPending.store(true);
            }
        }

        bool convertLegacyJog(const char* units, char* command) {
            // Setas em GRBL-M3: G21 G54, G91, G1 com um eixo, F e S0.
            // Reconstruir como $J= preserva os limites e nao altera os modos do trabalho.
            if (lineLength > maxJogLength || strncasecmp(line, "G1", 2) != 0) {
                return false;
            }
            constexpr char words[] = "XYZFS";
            uint8_t seen = 0;
            uint8_t movingAxes = 0;
            uint8_t index = 2;
            size_t length = snprintf(command, maxJogLength + 1, "$J=%sG91", units);
            while (line[index]) {
                index += strspn(line + index, " \t");
                if (!line[index]) {
                    break;
                }
                const char letter = toupper(static_cast<unsigned char>(line[index++]));
                const char* word = strchr(words, letter);
                if (!word || (seen & bit(word - words))) {
                    return false;
                }
                seen |= bit(word - words);
                const uint8_t number = index;
                float value;
                if (!read_float(line, &index, &value) || !std::isfinite(value)) {
                    return false;
                }
                if (letter == 'S') {
                    if (value != 0) {
                        return false;
                    }
                    continue;
                }
                if (letter == 'F' && value <= 0) {
                    return false;
                }
                if (letter != 'F' && value != 0 && ++movingAxes > 1) {
                    return false;
                }
                const size_t digits = index - number;
                if (length + 1 + digits > maxJogLength) {
                    return false;
                }
                command[length++] = letter;
                memcpy(command + length, line + number, digits);
                length += digits;
            }
            command[length] = '\0';
            return (seen & 0x07) && (seen & (bit(3) | bit(4))) == (bit(3) | bit(4));
        }

        bool handleLegacyJog() {
            if (strcasecmp(line, "G21 G54") == 0 || strcasecmp(line, "G20 G54") == 0) {
                jogUnits = (line[2] == '1') ? "G21" : "G20";
                relativeJogPrefix = false;
                lastJogPrefix = millis();
                return false; // A preparacao ainda recebe o ok normal.
            }
            const bool recent = jogUnits && millis() - lastJogPrefix <= jogPrefixTimeoutMs;
            if (recent && !relativeJogPrefix && strcasecmp(line, "G91") == 0) {
                relativeJogPrefix = true;
                lastJogPrefix = millis();
                return false;
            }
            const char* units = jogUnits;
            jogUnits = nullptr;
            char command[maxJogLength + 1];
            if (recent && relativeJogPrefix && convertLegacyJog(units, command)) {
                queueJog(command);
                return true;
            }
            return false;
        }

        void receiveLine() {
            line[lineLength] = '\0';
            if (strcasecmp(line, beginCommand) == 0) {
                startJob();
                return;
            }
            const bool run = strcasecmp(line, runCommand) == 0;
            if (run || strcasecmp(line, endCommand) == 0) {
                finishJob(run);
                return;
            }
            if (!lineLength) {
                sd_capture_reply("ok\r\n");
                return;
            }

            if (!sdOwned) {
                if (handleLegacyJog()) {
                    return;
                }
                if (strncasecmp(line, "$J=", 3) == 0) {
                    queueJog(line);
                } else if (!strcmp(line, "$I") || !strcmp(line, "$$") || !strcmp(line, "$G") || !strcmp(line, "$#") || !strcmp(line, "$N")) {
                    const auto result = system_execute_line(line, CLIENT_SD_CAPTURE, AuthenticationLevel::LEVEL_GUEST);
                    if (result == Error::Ok) {
                        sd_capture_reply("ok\r\n");
                    } else {
                        grbl_sendf(CLIENT_SD_CAPTURE, "error:%u\r\n", static_cast<unsigned>(result));
                    }
                } else if (isSetupCommand(line)) {
                    sd_capture_reply("ok\r\n");
                } else {
                    // Informe somente o primeiro token, sem valores de configuracao.
                    const size_t tokenLength = strcspn(line, " \t=");
                    grbl_sendf(CLIENT_SD_CAPTURE, "[MSG:SD: comando fora da gravacao: %.*s]\r\nerror:3\r\n",
                               static_cast<int>(std::min(tokenLength, size_t(24))), line);
                }
                return;
            }

            // Comandos GRBL internos nunca entram no arquivo executavel.
            const char* first = line + strspn(line, " \t");
            if (*first == '$' || *first == '[' || get_sd_state(false) != SDState::BusyUploading) {
                reject("linha de controle ou cartao indisponivel");
                return;
            }
            line[lineLength] = '\n';
            const size_t bytes = lineLength + 1;
            if (job.write(reinterpret_cast<const uint8_t*>(line), bytes) != bytes) {
                reject("falha ao escrever no cartao");
                return;
            }
            capturedBytes += bytes;
            lastJobData = millis();
            sd_capture_reply("ok\r\n");
        }

        void receiveByte(uint8_t data) {
            if (data == '?') {
                // Run aqui indica transferencia em andamento. Fora da transferencia,
                // a consulta mostra o estado real, inclusive um trabalho iniciado na TS35.
                const bool runningFromSd = get_sd_state(false) == SDState::BusyPrinting && SD_client == CLIENT_SD_CAPTURE;
                const char* state = sdOwned ? (paused ? "Hold:0" : "Run") : nullptr;
                if (!state && (runPending.load() || runningFromSd) && sys.state == State::Idle) {
                    state = "Run";
                }
                report_realtime_status(CLIENT_SD_CAPTURE, state);
                return;
            }
            if (data == static_cast<uint8_t>(Cmd::Reset)) {
                // Mesmo no perfil de gravacao, Parar deve interromper um trabalho real.
                execute_realtime_command(Cmd::Reset, CLIENT_SD_CAPTURE);
                cancelRequested.exchange(false);
                stopCapture();
                report_init_message(CLIENT_SD_CAPTURE);
                return;
            }
            if (data == '!' || data == '~') {
                if (sdOwned) {
                    paused = data == '!';
                    lastJobData = millis();
                } else if (manualJog || get_sd_state(false) == SDState::BusyPrinting) {
                    execute_realtime_command(static_cast<Cmd>(data), CLIENT_SD_CAPTURE);
                }
                return;
            }
            if (data == static_cast<uint8_t>(Cmd::JogCancel)) {
                jogPending.store(false);
                if (manualJog || jogExecuting) {
                    execute_realtime_command(Cmd::JogCancel, CLIENT_SD_CAPTURE);
                }
                return;
            }
            if (data == '\r' || data == '\n') {
                if (!(data == '\n' && previousCR) && !discardLine) {
                    receiveLine();
                }
                previousCR = data == '\r';
                lineLength = 0;
                discardLine = false;
                return;
            }
            previousCR = false;
            if (!discardLine) {
                if ((data < 32 && data != '\t') || data == 127 || lineLength == maxLineLength) {
                    discardLine = true;
                    reject("linha invalida ou longa demais");
                } else {
                    line[lineLength++] = data;
                }
            }
        }
    }

    bool sd_capture_begin() {
        if (!lock || xSemaphoreTakeRecursive(lock, portMAX_DELAY) != pdTRUE) {
            return false;
        }
        listener.begin();
        listener.setNoDelay(true);
        const bool active = listener;
        xSemaphoreGiveRecursive(lock);
        return active;
    }

    void sd_capture_end() {
        if (lock && xSemaphoreTakeRecursive(lock, portMAX_DELAY) == pdTRUE) {
            closeClient();
            listener.end();
            xSemaphoreGiveRecursive(lock);
        }
    }

    void sd_capture_reply(const char* text) {
        if (lock && xSemaphoreTakeRecursive(lock, portMAX_DELAY) == pdTRUE) {
            client.print(text);
            xSemaphoreGiveRecursive(lock);
        }
    }

    void sd_capture_process_jog() {
        if (!jogPending.load() || !lock || xSemaphoreTakeRecursive(lock, 0) != pdTRUE) {
            return;
        }
        if (!jogPending.exchange(false) || cancelRequested.load() || !client.connected() || sys_rt_exec_state.bit.reset || sys.abort) {
            xSemaphoreGiveRecursive(lock);
            return;
        }
        const uint32_t origin = connectionId;
        char command[sizeof(jogLine)];
        memcpy(command, jogLine, sizeof(command));
        jogExecuting = true;
        xSemaphoreGiveRecursive(lock);

        // O jog usa o parser e os limites do GRBL na mesma tarefa dos demais movimentos.
        Error result = Error::AnotherInterfaceBusy;
        if (sys.state == State::Idle && get_sd_state(false) < SDState::Busy && !sys_rt_exec_state.bit.reset && !sys.abort &&
            gc_state.modal.spindle == SpindleState::Disable) {
            result = execute_line(command, CLIENT_SD_CAPTURE, AuthenticationLevel::LEVEL_GUEST);
        }

        if (xSemaphoreTakeRecursive(lock, portMAX_DELAY) == pdTRUE) {
            jogExecuting = false;
            if (origin == connectionId && !cancelRequested.load() && !sys_rt_exec_state.bit.reset && !sys.abort) {
                manualJog = result == Error::Ok && sys.state == State::Jog;
                if (result == Error::Ok) {
                    sd_capture_reply("ok\r\n");
                } else {
                    grbl_sendf(CLIENT_SD_CAPTURE, "error:%u\r\n", static_cast<unsigned>(result));
                }
            } else if (result == Error::Ok && sys.state == State::Jog) {
                execute_realtime_command(Cmd::JogCancel, CLIENT_SD_CAPTURE);
            }
            xSemaphoreGiveRecursive(lock);
        }
    }

    void sd_capture_process_run() {
        if (!runPending.load() || !lock || xSemaphoreTakeRecursive(lock, 0) != pdTRUE) {
            return;
        }
        if (runPending.exchange(false) && client.connected() && !cancelRequested.load() &&
            !sys_rt_exec_state.bit.reset && !sys.abort) {
            if (sys.state != State::Idle || sys.suspend.value || plan_get_current_block() ||
                gc_state.modal.spindle != SpindleState::Disable || !openFile(SD, path)) {
                grbl_sendf(CLIENT_SD_CAPTURE, "[MSG:SD: arquivo guardado, mas nao foi possivel iniciar]\r\nerror:%u\r\n",
                           static_cast<unsigned>(Error::AnotherInterfaceBusy));
            } else if (cancelRequested.load() || sys_rt_exec_state.bit.reset || sys.abort || !client.connected()) {
                closeFile();
            } else {
                mks_grbl.carve_times = 0;
                SD_client = CLIENT_SD_CAPTURE;
                SD_auth_level = AuthenticationLevel::LEVEL_GUEST;
                SD_ready_next = true;
                grbl_sendf(CLIENT_SD_CAPTURE, "[MSG:SD: executando %s]\r\nok\r\n", path);
            }
        }
        xSemaphoreGiveRecursive(lock);
    }

    void sd_capture_request_cancel() {
        cancelRequested.store(true);
    }

    void sd_capture_handle() {
        if (!lock || xSemaphoreTakeRecursive(lock, 0) != pdTRUE) {
            return;
        }
        if (cancelRequested.exchange(false)) {
            stopCapture();
        }
        if (sys.state != State::Jog) {
            manualJog = false;
        }
        if (listener) {
            if (!client.connected()) {
                closeClient();
                if (listener.hasClient()) {
                    client = listener.available();
                    if (client.connected()) {
                        report_init_message(CLIENT_SD_CAPTURE);
                    }
                }
            } else if (listener.hasClient()) {
                WiFiClient extra = listener.available();
                extra.print("[MSG:SD: outra sessao ja conectada]\r\nerror:120\r\n");
                extra.stop();
            }
            if (client.connected()) {
                // Ctrl-X da prioridade a parada sobre o restante do lote, inclusive CaptureEnd.
                uint8_t bytes[256];
                const int available = client.available();
                const int count = available > 0 ? client.read(bytes, std::min(available, static_cast<int>(sizeof(bytes)))) : 0;
                if (count > 0 && memchr(bytes, static_cast<uint8_t>(Cmd::Reset), count)) {
                    receiveByte(static_cast<uint8_t>(Cmd::Reset));
                } else if (sdOwned && !paused && millis() - lastJobData > idleTimeoutMs) {
                    sd_capture_reply("[MSG:SD: tempo limite de gravacao; arquivo parcial descartado]\r\nerror:120\r\n");
                    closeClient();
                } else {
                    for (int i = 0; i < count; ++i) {
                        if (cancelRequested.exchange(false)) {
                            stopCapture();
                            break;
                        }
                        receiveByte(bytes[i]);
                    }
                }
            }
        }
        xSemaphoreGiveRecursive(lock);
    }
}
#endif
