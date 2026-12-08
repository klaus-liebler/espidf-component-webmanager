#pragma once
#include <sdkconfig.h>
#include <cstring>
#include <cctype>
#include <cstdlib>
#include <ctime>
#include <algorithm>
#include <vector>

#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/queue.h>
#include <freertos/timers.h>
#include <esp_ota_ops.h>
#include <esp_app_desc.h>
#include <esp_partition.h>
#include <esp_timer.h>
#include <esp_chip_info.h>
#include <esp_mac.h>
#include <esp_wifi.h>
#include "esp_netif.h"

#include "esp_tls.h"
#include <hal/efuse_hal.h>
#include <nvs_flash.h>
#include <lwip/err.h>
#include <lwip/sys.h>
#include <lwip/api.h>
#include <lwip/netdb.h>
#include <lwip/ip4_addr.h>
#include <driver/gpio.h>
#include <nvs.h>
#include <spi_flash_mmap.h>
#include <esp_sntp.h>
#include <time.h>
#include <mdns.h>
#include <common-esp32.hh>
#include <esp_log.h>
#include <sys/time.h>
#include <sys/stat.h>
#include <dirent.h>
#include <mbedtls/md.h>
#if (CONFIG_HTTPD_MAX_REQ_HDR_LEN < 1024)
#error "CONFIG_HTTPD_MAX_REQ_HDR_LEN<1024 (Max HTTP Request Header Length)"
#endif

#ifndef CONFIG_HTTPD_WS_SUPPORT
#error "Enable Websocket support for HTTPD in menuconfig"
#endif
#include "esp_vfs.h"

#define TAG "WMAN"
#include "webmanager_constants.hh"
#include "webmanager_interfaces.hh"
#include "webmanager_async_response.hh"
#include "wsprotocol_cpp/ws_protocol.hh"
#include "station_package.hh"

namespace webmanager
{
    extern const char webmanager_html_br_start[] asm("_binary_index_compressed_br_start");
    extern const size_t webmanager_html_br_length asm("index_compressed_br_length");

    // Netzwerk-AGNOSTISCHE Basis des Webmanagers: HTTP(S)-Server-Handler, Login/Sessions/Rollen,
    // Nutzerverwaltung, Auslieferung der SPA, Websocket-Endpunkt inkl. Plugin-Dispatch, OTA,
    // Datei-Endpunkte, mDNS und SNTP. Enthaelt bewusst KEINEN WLAN-Code -- die konkrete
    // Netzwerk-Anbindung wird von abgeleiteten Klassen ueber die virtuellen Hooks beigesteuert:
    //   webmanager::M           -- WLAN (STA + AccessPoint-Fallback + Supervisor-State-Machine)
    //   webmanager_eth_only::M  -- reines Ethernet (Board bringt ETH bereits vor Begin() hoch)
    class aWebmanagerBase : public webmanager::iWebmanagerCallback
    {
    protected:
        // Wird im Konstruktor gesetzt. Wird von den statischen Trampolinen (ws_async_send,
        // SNTP-Callback) gebraucht, die keinen 'this'-Zeiger mitbekommen. Es gibt pro Geraet
        // genau eine Webmanager-Instanz (die konkrete Klasse haelt zusaetzlich ihr eigenes,
        // typisiertes GetSingleton()).
        static inline aWebmanagerBase *instance{nullptr};

        uint8_t *http_buffer;
        // The answer of the request being handled (httpd task; the largest answer of a plugin, the
        // fingerprint list, needs 8 KB). answered: its Responder has sent something.
        static constexpr size_t ANSWER_BUFFER_SIZE{8192};
        uint8_t *answer_buffer;
        bool answered{false};
        const char *hostname{nullptr};

        httpd_handle_t http_server{nullptr};
        int websocket_file_descriptor{-1};
        // Socket des Websocket-Frames, der gerade bearbeitet wird (httpd-Task): die direkte Antwort
        // geht dorthin, nicht an die zuletzt aktive Verbindung (websocket_file_descriptor) - sonst
        // landet sie bei einer anderen Verbindung (zweiter Tab, alter Socket vor einem Neuladen) und
        // der Anfragende wartet bis zum Timeout.
        int answer_fd{-1};
        httpd_req_t *answer_req{nullptr}; // nur waehrend der Bearbeitung eines Frames (httpd-Task)

        // Stationspaket (s. station_package.hh), nur aktiv nach EnableStationPackage().
        bool stationPackageEnabled{false};
        char stationNodeId[32]{};
        uint8_t stationCompatId[32]{};
        std::string stationDir;          // z. B. "/spiffs"
        bool packagedWebUiActive{false}; // gueltiges Paket mit Web-UI vorhanden -> wird statt der eingebauten ausgeliefert
        char webUiVersion[17]{"builtin"};  // erste 8 Byte des SHA-256 der Web-UI als Hex, sonst "builtin"
        char webUiCookie[48]{};
        // Aktuell authentifizierter Nutzer der (einzigen) offenen Websocket-Verbindung -- fuer
        // rollenbasierte Autorisierung durch Plugins/Message-Handler (s. GetCurrentSessionRoles()).
        std::string current_ws_username{""};
        uint8_t current_ws_roles{0};

        // Schuetzt ausschliesslich das Session-Array (Login/Logout/Validierung aus dem
        // HTTPD-Task heraus). Bewusst getrennt von der WLAN-Zustandssperre in webmanager::M --
        // die beiden schuetzen disjunkte Zustaende, und die Basis darf keinen WLAN-Zustand kennen.
        SemaphoreHandle_t sessions_semaphore{nullptr};

        using Role = WsProtocol::usermanagement::Role;

        // Bootstrap-Zugangsdaten aus Begin(...) -- werden NUR verwendet, um beim allerersten Start
        // (User-Store unter /spiffs/users/ ist leer) einen einzigen Admin-Nutzer anzulegen. Danach ist
        // der User-Store (s.u.) die alleinige Quelle der Wahrheit fuer Zugangsdaten.
        std::string bootstrap_admin_username{""};
        std::string bootstrap_admin_password{""};

        // Ein serverseitig gehaltener Login-Session-Slot (Opaque-Token-Schema, s.
        // docs/plan_v2/03-wifimanager-review.md). Mehrere Slots statt vormals nur eines einzigen
        // globalen Tokens -- ermoeglicht mehreren Nutzern/Browsern gleichzeitig eingeloggt zu sein
        // (unabhaengig von der Websocket-Verbindung, von der es weiterhin nur eine gleichzeitig aktive
        // gibt).
        struct Session
        {
            std::string token{""};
            std::string username{""};
            uint8_t roles{0};
            time_t expiry_us{0};
            bool InUse() const { return !token.empty(); }
        };
        Session sessions[MAX_SESSIONS]{};

        // Ein persistierter Nutzerdatensatz (s. best_binary_buffers_schema/usermanagement.cs), im
        // Arbeitsspeicher entpackt (die vom generierten Decode() gelieferten Payload-Zeiger zeigen in
        // einen kurzlebigen Lese-Puffer, s. load_user()).
        struct StoredUser
        {
            std::string username{""};
            std::string salt{""};
            std::string passwordHash{""};
            uint8_t roles{0};
            uint32_t epoch{0};
        };

        std::vector<iWebmanagerPlugin *> *plugins{nullptr};

        aWebmanagerBase()
        {
            http_buffer = new uint8_t[HTTP_BUFFER_SIZE];
            answer_buffer = new uint8_t[ANSWER_BUFFER_SIZE];
            instance = this;
        }

        // Generischer IP_EVENT-Handler. ETH-Ereignisse werden hier direkt behandelt (sie sind
        // netzwerk-agnostisch im Sinne von "kein WLAN-Zustand noetig"), alles andere (STA_GOT_IP,
        // STA_LOST_IP, ASSIGNED_IP_TO_CLIENT, ...) wird an OnIpEvent() der abgeleiteten Klasse
        // weitergereicht.
        void ip_event_handler(esp_event_base_t event_base, int32_t event_id, void *event_data)
        {
            switch (event_id)
            {
            case IP_EVENT_ETH_GOT_IP:
            {
                const ip_event_got_ip_t *event = (ip_event_got_ip_t *)event_data;
                const esp_netif_ip_info_t *ip = &(event->ip_info);
                ESP_LOGI(TAG, "ETHERNET got IP from DHCP: {'ip':'" IPSTR "', 'netmask':'" IPSTR "','gw':'" IPSTR "', 'hostname':'%s'}", IP2STR(&ip->ip), IP2STR(&ip->netmask), IP2STR(&ip->gw), hostname);
                esp_sntp_init(); // seems to be safe if called twice (ETH and WIFI STA!)
                break;
            }
            case IP_EVENT_ETH_LOST_IP:
            {
                ESP_LOGI(TAG, "IP_EVENT_ETH_LOST_IP");
                break;
            }
            default:
                OnIpEvent(event_id, event_data);
                break;
            }
        }

        void sntp_handler()
        {
            time_t now;
            char strftime_buf[64];
            struct tm timeinfo;
            time(&now);
            localtime_r(&now, &timeinfo);
            strftime(strftime_buf, sizeof(strftime_buf), "%c", &timeinfo);
            ESP_LOGI(TAG, "Notification of a time synchronization. The current date/time in Berlin is: %s", strftime_buf);
            for (const auto &p : *this->plugins)
            {
                p->OnTimeUpdate(this);
            }
            // LogJournal(messagecodes::C::SNTP, esp_timer_get_time() / 1000);
        }

        static void ws_async_send(void *arg)
        {
            aWebmanagerBase *myself = aWebmanagerBase::instance;
            AsyncResponse *a = static_cast<AsyncResponse *>(arg);
            assert(a);
            assert(a->buffer);
            assert(a->buffer_len);
            assert(myself);
            if (myself->http_server && a->fd != -1)
            {
                httpd_ws_frame_t ws_pkt = {false, false, HTTPD_WS_TYPE_BINARY, a->buffer, a->buffer_len};
                esp_err_t ret = httpd_ws_send_frame_async(myself->http_server, a->fd, &ws_pkt);
                if (ret == ESP_OK)
                {
                    ESP_LOGD(TAG, "httpd_ws_send_frame_async: fd %d, data_len:%u", a->fd, ws_pkt.len);
                }
                else
                {
                    ESP_LOGW(TAG, "httpd_ws_send_frame_async failed (0x%x), %u bytes lost. Closing websocket session fd %d", (unsigned int)ret, (unsigned)a->buffer_len, a->fd);
                    httpd_sess_trigger_close(myself->http_server, a->fd);
                    if (myself->websocket_file_descriptor == a->fd)
                        myself->websocket_file_descriptor = -1;
                }
                // should be syncronous. So the buffer can be deleted, when the function returns
            }
            delete a;
        }

        void close_active_websocket_before_ap_shutdown()
        {
            if (!http_server || websocket_file_descriptor == -1)
            {
                return;
            }

            const int ws_fd = websocket_file_descriptor;

            if (httpd_ws_get_fd_info(http_server, ws_fd) == HTTPD_WS_CLIENT_WEBSOCKET)
            {
                uint8_t close_payload[2] = {0x03, 0xE8}; // 1000 = normal closure
                httpd_ws_frame_t close_pkt = {false, false, HTTPD_WS_TYPE_CLOSE, close_payload, sizeof(close_payload)};
                esp_err_t send_ret = httpd_ws_send_frame_async(http_server, ws_fd, &close_pkt);
                if (send_ret != ESP_OK)
                {
                    ESP_LOGW(TAG, "Failed to send websocket close frame to fd %d (%d)", ws_fd, send_ret);
                }
            }

            httpd_sess_trigger_close(http_server, ws_fd);
            websocket_file_descriptor = -1;
            ESP_LOGI(TAG, "Closed active websocket session fd %d before AP shutdown", ws_fd);
        }

        esp_err_t handle_webmanager_ws(httpd_req_t *req)
        {
            if (req->method == HTTP_GET)
            {
                // Validate session token on WebSocket handshake
                std::string username;
                uint8_t roles = 0;
                if (!authenticate_request(req, username, roles))
                {
                    ESP_LOGW(TAG, "WebSocket: No valid session token");
                    httpd_resp_send_err(req, HTTPD_401_UNAUTHORIZED, "Anmeldung erforderlich");
                    return ESP_FAIL;
                }

                // Fuer rollenbasierte Autorisierung durch Plugins/Message-Handler, s.
                // GetCurrentSessionRoles(). Es gibt ohnehin nur eine gleichzeitig aktive
                // Websocket-Verbindung (s. websocket_file_descriptor), also genuegt ein einzelnes Feld.
                current_ws_username = username;
                current_ws_roles = roles;
                ESP_LOGI(TAG, "WebSocket connection authenticated as '%s' (roles=0x%02x) and opened (fd=%d)", username.c_str(), roles, (int)httpd_req_to_sockfd(req));
                return ESP_OK;
            }

            httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
            httpd_resp_set_hdr(req, "Access-Control-Allow-Methods", "GET, POST, OPTIONS");
            httpd_resp_set_hdr(req, "Access-Control-Allow-Headers", "Content-Type");

            httpd_ws_frame_t ws_pkt = {false, false, HTTPD_WS_TYPE_BINARY, nullptr, 0};

            // always store the last websocket file descriptor (Ziel fuer Benachrichtigungen ohne Anfrage);
            // die direkte Antwort auf diesen Frame geht an seinen eigenen Socket (answer_fd)
            this->websocket_file_descriptor = httpd_req_to_sockfd(req);
            this->answer_fd = this->websocket_file_descriptor;

            /* Set max_len = 0 to get the frame len */
            esp_err_t ret = httpd_ws_recv_frame(req, &ws_pkt, 0);
            if (ret != ESP_OK)
            {
                // Bad/malformed websocket frames can happen during disconnect/AP transitions.
                // Never abort the device from this callback.
                if (ret == ESP_ERR_INVALID_STATE)
                {
                    ESP_LOGW(TAG, "Ignoring websocket frame in invalid state (%d)", ret);
                    return ESP_OK;
                }
                ESP_LOGW(TAG, "httpd_ws_recv_frame(header) failed with %d", ret);
                return ret;
            }
            if (ws_pkt.len == 0 || ws_pkt.type != HTTPD_WS_TYPE_BINARY)
            {
                ESP_LOGE(TAG, "Received an empty or an non binary websocket frame");
                return ESP_OK;
            }
            uint8_t *buf = new uint8_t[ws_pkt.len];
            assert(buf);
            ws_pkt.payload = buf;
            ret = httpd_ws_recv_frame(req, &ws_pkt, ws_pkt.len);

            if (ret != ESP_OK)
            {
                ESP_LOGE(TAG, "httpd_ws_recv_frame failed with %d", ret);
                delete[] buf;
                return ret;
            }
            WsProtocol::FrameHeader header{};
            if (!WsProtocol::ReadHeader(buf, ws_pkt.len, header))
            {
                ESP_LOGW(TAG, "Ignoring short websocket binary frame (len=%u)", (unsigned)ws_pkt.len);
                delete[] buf;
                return ESP_OK;
            }
            // one answer at a time (the httpd task): one buffer. Die direkte Antwort geht synchron ueber
            // diesen Request raus (send_answer -> httpd_ws_send_frame), nicht ueber httpd_queue_work:
            // die Warteschlange kann gerade voll sein (FirmwareLogPlugin schickt nach RequestLogHistory
            // seinen ganzen Puffer) - die Antwort ging dann still verloren, der Browser wartete bis zum Timeout.
            answered = false;
            answer_req = req;
            WsProtocol::Responder reply(header, answer_buffer, ANSWER_BUFFER_SIZE, send_answer, this);
            eMessageReceiverResult success = ProvideWebsocketMessage(this, reply, buf, ws_pkt.len);
            if (success == eMessageReceiverResult::NOT_FOR_ME && plugins)
            {
                for (auto p : *plugins)
                {
                    success = p->ProvideWebsocketMessage(this, reply, buf, ws_pkt.len);
                    if (success != eMessageReceiverResult::NOT_FOR_ME)
                    {
                        break;
                    }
                }
            }
            if (success == eMessageReceiverResult::NOT_FOR_ME)
            {
                ESP_LOGW(TAG, "Not yet implemented request for namespace %u, neither internal nor in a plugin", (unsigned)header.namespaceId);
                reply.Error(WsProtocol::ErrorCode::UnknownMessage, "unknown message");
            }
            else if (success == eMessageReceiverResult::FOR_ME_BUT_FAILED)
            {
                ESP_LOGW(TAG, "Request for namespace %u has been implemented by plugin, but processing failed", (unsigned)header.namespaceId);
                if (!answered) reply.Error(WsProtocol::ErrorCode::Failed, "the request failed");
            }
            answer_req = nullptr;
            delete[] buf;
            return ESP_OK;
        }

        // Firmware-Upload (OTA). Fehler fuehren zu einer HTTP-Fehlerantwort, nie zu einem Neustart
        // mitten im Upload; ein abgebrochener Upload gibt seine Ressourcen frei (esp_ota_abort). Ein
        // Image eines anderen Projekts (esp_app_desc_t::project_name) wird nicht aktiviert. Mit
        // CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE startet die neue Firmware "auf Probe" und muss sich per
        // CallMeAfterInitializationToMarkCurrentPartitionAsValid() bestaetigen, sonst kehrt der
        // Bootloader beim naechsten Neustart zur alten zurueck.
        esp_err_t handle_ota_post(httpd_req_t *req)
        {
            if (!require_login(req)) return ESP_FAIL;
            ESP_LOGI(TAG, "in handle_ota_post, %u bytes", (unsigned)req->content_len);
            const esp_partition_t *ota_partition = esp_ota_get_next_update_partition(NULL);
            if (ota_partition == nullptr || req->content_len == 0)
            {
                httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, ota_partition == nullptr ? "Keine OTA-Partition" : "Leere Datei");
                return ESP_FAIL;
            }
            esp_ota_handle_t ota_handle;
            esp_err_t err = esp_ota_begin(ota_partition, OTA_SIZE_UNKNOWN, &ota_handle);
            if (err != ESP_OK)
            {
                ESP_LOGE(TAG, "esp_ota_begin failed: %s", esp_err_to_name(err));
                httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Firmware-Update konnte nicht beginnen");
                return ESP_FAIL;
            }

            char buf[1024];
            size_t remaining = req->content_len;
            int timeouts = 0;
            constexpr int MAX_TIMEOUTS = 5;
            while (remaining > 0)
            {
                const int recv_len = httpd_req_recv(req, buf, std::min(remaining, sizeof(buf)));
                if (recv_len == HTTPD_SOCK_ERR_TIMEOUT && ++timeouts <= MAX_TIMEOUTS)
                {
                    continue; // Timeout: erneut versuchen
                }
                if (recv_len <= 0)
                {
                    ESP_LOGE(TAG, "OTA upload: receive failed (%d)", recv_len);
                    esp_ota_abort(ota_handle);
                    httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Fehler beim Empfang");
                    return ESP_FAIL;
                }
                timeouts = 0;
                err = esp_ota_write(ota_handle, buf, recv_len);
                if (err != ESP_OK)
                {
                    ESP_LOGE(TAG, "esp_ota_write failed: %s", esp_err_to_name(err));
                    esp_ota_abort(ota_handle);
                    httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Fehler beim Schreiben in den Flash");
                    return ESP_FAIL;
                }
                remaining -= recv_len;
            }

            // esp_ota_end gibt das Handle in jedem Fall frei (auch bei Fehler) und prueft das Image
            err = esp_ota_end(ota_handle);
            if (err != ESP_OK)
            {
                ESP_LOGE(TAG, "esp_ota_end failed: %s", esp_err_to_name(err));
                httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, err == ESP_ERR_OTA_VALIDATE_FAILED ? "Firmware-Datei ungueltig" : "Firmware-Update konnte nicht abgeschlossen werden");
                return ESP_FAIL;
            }
            esp_app_desc_t newDesc{};
            const esp_app_desc_t *runningDesc = esp_app_get_description();
            if (esp_ota_get_partition_description(ota_partition, &newDesc) != ESP_OK ||
                strncmp(newDesc.project_name, runningDesc->project_name, sizeof(newDesc.project_name)) != 0)
            {
                ESP_LOGE(TAG, "OTA image is for project '%s', running '%s' -- not activated", newDesc.project_name, runningDesc->project_name);
                httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Firmware-Datei gehoert zu einem anderen Projekt");
                return ESP_FAIL;
            }
            err = esp_ota_set_boot_partition(ota_partition);
            if (err != ESP_OK)
            {
                ESP_LOGE(TAG, "esp_ota_set_boot_partition failed: %s", esp_err_to_name(err));
                httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Firmware konnte nicht aktiviert werden");
                return ESP_FAIL;
            }

            ESP_LOGI(TAG, "OTA: '%s' version '%s' written, rebooting", newDesc.project_name, newDesc.version);
            httpd_resp_sendstr(req, "Firmware-Update abgeschlossen, die Station startet neu.\n");
            vTaskDelay(500 / portTICK_PERIOD_MS);
            esp_restart();
            return ESP_OK;
        }

        esp_err_t http_resp_dir_html(httpd_req_t *req, const char *dirpath)
        {
            struct dirent *entry;
            DIR *dir = opendir(dirpath);
            if (!dir)
            {
                ESP_LOGE(TAG, "Failed to stat dir : %s", dirpath);
                httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "Directory does not exist");
                return ESP_FAIL;
            }
            httpd_resp_set_type(req, "application/json");
            httpd_resp_sendstr_chunk(req, "{'files':[");
            while ((entry = readdir(dir)) != nullptr)
            {
                if (entry->d_type == DT_DIR)
                    continue;
                httpd_resp_sendstr_chunk(req, "'");
                httpd_resp_sendstr_chunk(req, entry->d_name);
                httpd_resp_sendstr_chunk(req, "',");
            }
            closedir(dir);
            dir = opendir(dirpath);

            httpd_resp_sendstr_chunk(req, "], 'dirs':[");
            while ((entry = readdir(dir)) != nullptr)
            {
                if (entry->d_type != DT_DIR)
                    continue;
                httpd_resp_sendstr_chunk(req, "'");
                httpd_resp_sendstr_chunk(req, entry->d_name);
                httpd_resp_sendstr_chunk(req, "',");
            }
            closedir(dir);
            httpd_resp_sendstr_chunk(req, "]}");
            httpd_resp_sendstr_chunk(req, NULL);
            return ESP_OK;
        }

        esp_err_t handle_files_get(httpd_req_t *req)
        {
            if (!require_login(req)) return ESP_FAIL;
            FILE *fd = nullptr;
            struct stat file_stat;

            const char *path = req->uri + FILES_BASE_PATH_LEN;
            ESP_LOGI(TAG, "Got GET files for filename %s ", path);

            httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
            httpd_resp_set_hdr(req, "Access-Control-Allow-Methods", "GET, POST, OPTIONS");
            httpd_resp_set_hdr(req, "Access-Control-Allow-Headers", "Content-Type");

            /* If name has trailing '/', respond with directory contents */
            if (path[strlen(path) - 1] == '/')
            {
                return http_resp_dir_html(req, path);
            }

            if (stat(path, &file_stat) == -1)
            {
                httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "File does not exist");
                return ESP_FAIL;
            }

            fd = fopen(path, "r");
            if (!fd)
            {
                ESP_LOGE(TAG, "Failed to read existing file : %s", path);
                httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Failed to read existing file");
                return ESP_FAIL;
            }

            ESP_LOGI(TAG, "Sending file : %s (%ld bytes)...", path, file_stat.st_size);

            size_t chunksize;
            do
            {
                /* Read file in chunks into the scratch buffer */
                chunksize = fread(http_buffer, 1, HTTP_BUFFER_SIZE, fd);

                if (chunksize > 0)
                {
                    if (httpd_resp_send_chunk(req, (const char *)http_buffer, chunksize) != ESP_OK)
                    {
                        fclose(fd);
                        ESP_LOGE(TAG, "File sending failed!");
                        httpd_resp_sendstr_chunk(req, nullptr);
                        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Failed to send file");
                        return ESP_FAIL;
                    }
                }
            } while (chunksize != 0);

            fclose(fd);
            httpd_resp_send_chunk(req, nullptr, 0);
            return ESP_OK;
        }

        esp_err_t handle_files_post(httpd_req_t *req)
        {
            if (!require_login(req)) return ESP_FAIL;
            FILE *fd = NULL;
            struct stat file_stat;

            httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
            httpd_resp_set_hdr(req, "Access-Control-Allow-Methods", "GET, POST, OPTIONS");
            httpd_resp_set_hdr(req, "Access-Control-Allow-Headers", "Content-Type");

            const char *path = req->uri + FILES_BASE_PATH_LEN;
            ESP_LOGI(TAG, "Got POST files for filename %s ", path);

            if (path[strlen(path) - 1] == '/')
            {
                ESP_LOGE(TAG, "We need a filename, not a directory name : %s", path);
                httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "We need a filename, not a directory name!");
                return ESP_FAIL;
            }

            if (false && stat(path, &file_stat) == 0)
            {
                // Files should be overwritten, hence "false &&"
                ESP_LOGE(TAG, "File already exists : %s", path);
                httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "File already exists");
                return ESP_FAIL;
            }

            if (req->content_len > MAX_FILE_SIZE)
            {
                ESP_LOGE(TAG, "File too large : %d bytes", req->content_len);
                httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "File too large");
                return ESP_FAIL;
            }

            fd = fopen(path, "w");
            if (!fd)
            {
                ESP_LOGE(TAG, "Failed to create file : %s", path);
                httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Failed to create file");
                return ESP_FAIL;
            }

            ESP_LOGI(TAG, "Receiving file : %s...", path);
            size_t received;
            size_t remaining = req->content_len;

            while (remaining > 0)
            {

                ESP_LOGI(TAG, "Remaining size : %d", remaining);
                /* Receive the file part by part into a buffer */
                if ((received = httpd_req_recv(req, (char *)http_buffer, std::min(remaining, HTTP_BUFFER_SIZE))) <= 0)
                {
                    if (received == HTTPD_SOCK_ERR_TIMEOUT)
                        continue;
                    /* In case of unrecoverable error,
                     * close and delete the unfinished file*/
                    fclose(fd);
                    unlink(path);
                    ESP_LOGE(TAG, "File reception failed!");
                    httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Failed to receive file");
                    return ESP_FAIL;
                }

                /* Write buffer content to file on storage */
                if (received && (received != fwrite(http_buffer, 1, received, fd)))
                {
                    /* Couldn't write everything to file!
                     * Storage may be full? */
                    fclose(fd);
                    unlink(path);

                    ESP_LOGE(TAG, "File write failed!");
                    httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Failed to write file to storage");
                    return ESP_FAIL;
                }
                remaining -= received;
            }

            fclose(fd);
            if (stat(path, &file_stat) != 0)
            {
                ESP_LOGE(TAG, "File stat was not possible. write failed!");
                httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "File stat was not possible. write failed!");
                return ESP_FAIL;
            }
            ESP_LOGI(TAG, "File reception for %s complete. File has %ldbytes", path, file_stat.st_size);
            httpd_resp_sendstr(req, "File uploaded successfully");
            return ESP_OK;
        }

        esp_err_t handle_files_delete(httpd_req_t *req)
        {
            if (!require_login(req)) return ESP_FAIL;
            struct stat file_stat;
            const char *path = req->uri + FILES_BASE_PATH_LEN;
            ESP_LOGI(TAG, "Got DELETE files for filename %s ", path);

            /* Filename cannot have a trailing '/' */
            if (path[strlen(path) - 1] == '/')
            {
                ESP_LOGE(TAG, "We need a filename, not a directory name : %s", path);
                httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "We need a filename, not a directory name!");
                return ESP_FAIL;
            }

            if (stat(path, &file_stat) == -1)
            {
                ESP_LOGE(TAG, "File does not exist : %s", path);
                httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "File does not exist");
                return ESP_FAIL;
            }

            ESP_LOGI(TAG, "Deleting file : %s", path);
            unlink(path);
            httpd_resp_sendstr(req, "File deleted successfully");
            return ESP_OK;
        }

        // Konstantzeitiger Vergleich (Laenge zuerst, dann XOR-Akkumulation ohne Early-Exit) --
        // ersetzt den vormaligen std::string==-Vergleich, der bei einem Zeichen-Mismatch frueh
        // abbricht und damit ein Timing-Seitenkanal ist. Kein externes Krypto-Lib noetig.
        static bool constant_time_equals(const std::string &a, const std::string &b)
        {
            if (a.size() != b.size()) return false;
            unsigned char diff = 0;
            for (size_t i = 0; i < a.size(); i++) diff |= (unsigned char)a[i] ^ (unsigned char)b[i];
            return diff == 0;
        }

        // --- Nutzerverwaltung: Passwort-Hashing (salted SHA-256) ---------------------------------------

        static std::string bytes_to_hex(const uint8_t *data, size_t len)
        {
            static const char *hexdigits = "0123456789abcdef";
            std::string out;
            out.resize(len * 2);
            for (size_t i = 0; i < len; i++)
            {
                out[i * 2] = hexdigits[data[i] >> 4];
                out[i * 2 + 1] = hexdigits[data[i] & 0x0F];
            }
            return out;
        }

        static std::string generate_salt_hex()
        {
            uint8_t salt[16];
            esp_fill_random(salt, sizeof(salt));
            return bytes_to_hex(salt, sizeof(salt));
        }

        // SHA256(salt || password), hex-kodiert. Ein einzelner SHA-256-Durchlauf statt eines
        // dedizierten Passwort-KDFs (PBKDF2/bcrypt/scrypt/Argon2) -- konsistent mit dem bisherigen
        // Sicherheitsniveau dieses Moduls (lokaler Access Point, physischer Zugriff fuer einen
        // Offline-Angriff auf die Datei noetig, s. docs/plan_v2/03-wifimanager-review.md), ohne neue
        // Abhaengigkeit ueber das bereits eingebundene mbedtls hinaus.
        static std::string hash_password(const std::string &salt_hex, const char *password)
        {
            mbedtls_md_context_t ctx;
            mbedtls_md_init(&ctx);
            mbedtls_md_setup(&ctx, mbedtls_md_info_from_type(MBEDTLS_MD_SHA256), 0);
            mbedtls_md_starts(&ctx);
            mbedtls_md_update(&ctx, (const uint8_t *)salt_hex.data(), salt_hex.size());
            mbedtls_md_update(&ctx, (const uint8_t *)password, strlen(password));
            uint8_t digest[32];
            mbedtls_md_finish(&ctx, digest);
            mbedtls_md_free(&ctx);
            return bytes_to_hex(digest, sizeof(digest));
        }

        // --- Nutzerverwaltung: Ablage als eine Datei pro Nutzer unter /spiffs/users/ --------------------
        // (s. Kommentar in best_binary_buffers_schema/usermanagement.cs, warum kein Array-Container-Typ)

        // Nur alphanumerisch/'_'/'-' -- verhindert Path-Traversal (kein '/', kein '.') beim Aufbau des
        // Dateipfads aus einem (potenziell von aussen kommenden, s. Login/Admin-Endpunkte) Benutzernamen.
        static bool is_valid_username(const char *username)
        {
            size_t len = username ? strlen(username) : 0;
            if (len == 0 || len > 32) return false;
            for (size_t i = 0; i < len; i++)
            {
                char c = username[i];
                if (!isalnum((unsigned char)c) && c != '_' && c != '-') return false;
            }
            return true;
        }

        static std::string user_file_path(const std::string &username)
        {
            return std::string("/spiffs/users/") + username + ".bin";
        }

        bool load_user(const std::string &username, StoredUser &out)
        {
            if (!is_valid_username(username.c_str())) return false;
            FILE *f = fopen(user_file_path(username).c_str(), "rb");
            if (!f) return false;
            uint8_t buf[512];
            size_t len = fread(buf, 1, sizeof(buf), f);
            fclose(f);
            WsProtocol::FrameHeader header{};
            if (!WsProtocol::ReadHeader(buf, len, header) || header.namespaceId != WsProtocol::usermanagement::NAMESPACE_ID ||
                header.messageTypeId != WsProtocol::usermanagement::UserRecord::TYPE_ID || header.flags != 0)
            {
                ESP_LOGE(TAG, "load_user('%s'): unexpected file header, ignoring (corrupt or wrong schema version?)", username.c_str());
                return false;
            }
            WsProtocol::usermanagement::UserRecord::Payload payload{};
            // a record that does not decode to its own name is unreadable (corrupt, or written with another
            // frame format) - never a user, so it can neither log in nor count as the admin
            if (!WsProtocol::usermanagement::UserRecord::Decode(buf, len, payload) || username != payload.username)
            {
                ESP_LOGE(TAG, "load_user('%s'): record unreadable, ignoring", username.c_str());
                return false;
            }
            out.username = payload.username;
            out.salt = payload.salt;
            out.passwordHash = payload.passwordHash;
            out.roles = payload.roles;
            out.epoch = payload.epoch;
            return true;
        }

        bool save_user(const StoredUser &user)
        {
            if (!is_valid_username(user.username.c_str())) return false;
            mkdir("/spiffs/users", 0777); // Fehler (z.B. existiert bereits) bewusst ignoriert
            WsProtocol::usermanagement::UserRecord::Payload payload{};
            payload.username = user.username.c_str();
            payload.salt = user.salt.c_str();
            payload.passwordHash = user.passwordHash.c_str();
            payload.roles = user.roles;
            payload.epoch = user.epoch;
            uint8_t buf[512];
            size_t written = WsProtocol::usermanagement::UserRecord::Encode(payload, buf, sizeof(buf));
            if (written == 0)
            {
                ESP_LOGE(TAG, "save_user('%s'): encoded record too large for buffer", user.username.c_str());
                return false;
            }
            FILE *f = fopen(user_file_path(user.username).c_str(), "wb");
            if (!f) return false;
            size_t ret = fwrite(buf, 1, written, f);
            fclose(f);
            return ret == written;
        }

        bool delete_user(const std::string &username)
        {
            if (!is_valid_username(username.c_str())) return false;
            return unlink(user_file_path(username).c_str()) == 0;
        }

        std::vector<std::string> list_usernames()
        {
            std::vector<std::string> result;
            DIR *dir = opendir("/spiffs/users");
            if (!dir) return result;
            struct dirent *entry;
            const std::string suffix = ".bin";
            while ((entry = readdir(dir)) != nullptr)
            {
                if (entry->d_type == DT_DIR) continue;
                std::string name(entry->d_name);
                if (name.size() > suffix.size() && name.compare(name.size() - suffix.size(), suffix.size(), suffix) == 0)
                    result.push_back(name.substr(0, name.size() - suffix.size()));
            }
            closedir(dir);
            return result;
        }

        int count_admins()
        {
            int count = 0;
            for (auto &name : list_usernames())
            {
                StoredUser u;
                if (load_user(name, u) && (u.roles & (uint8_t)Role::Admin)) count++;
            }
            return count;
        }

        // Also when the store holds only unreadable records (see load_user()): without a readable admin
        // nobody could log in to repair it.
        void bootstrap_default_admin_if_no_admin()
        {
            if (count_admins() > 0) return;
            ESP_LOGW(TAG, "No readable admin in the user store -- creating default admin user '%s' from Begin()-parameters. Change this password after first login!", bootstrap_admin_username.c_str());
            StoredUser admin;
            admin.username = bootstrap_admin_username;
            admin.salt = generate_salt_hex();
            admin.passwordHash = hash_password(admin.salt, bootstrap_admin_password.c_str());
            admin.roles = (uint8_t)Role::Admin;
            admin.epoch = 0;
            if (!save_user(admin))
                ESP_LOGE(TAG, "Failed to persist default admin user!");
        }

        static uint8_t parse_roles_csv(const char *roles_str)
        {
            if (!roles_str || roles_str[0] == 0) return (uint8_t)Role::Viewer;
            uint8_t roles = 0;
            std::string s(roles_str);
            size_t start = 0;
            while (start <= s.size())
            {
                size_t comma = s.find(',', start);
                std::string token = s.substr(start, comma == std::string::npos ? std::string::npos : comma - start);
                if (token == "Admin") roles |= (uint8_t)Role::Admin;
                else if (token == "Operator") roles |= (uint8_t)Role::Operator;
                else if (token == "Viewer") roles |= (uint8_t)Role::Viewer;
                if (comma == std::string::npos) break;
                start = comma + 1;
            }
            return roles == 0 ? (uint8_t)Role::Viewer : roles;
        }

        bool validate_credentials_and_load(const char *username, const char *password, StoredUser &outUser)
        {
            if (!username || !password || !is_valid_username(username)) return false;
            StoredUser user;
            if (!load_user(username, user)) return false;
            std::string computedHash = hash_password(user.salt, password);
            if (!constant_time_equals(computedHash, user.passwordHash)) return false;
            outUser = user;
            return true;
        }

        // Dekodiert application/x-www-form-urlencoded-Text in-place (Standard-Kodierung eines
        // <form method='POST'>-Submits ohne enctype-Angabe): '+' -> Leerzeichen, '%XX' -> Byte XX.
        // Fehlte bisher komplett in handle_login_post() -- Benutzername/Passwort mit Sonderzeichen
        // (Leerzeichen, '&', '=', Nicht-ASCII wie Umlaute) kamen dadurch percent-kodiert im
        // Rohtext an und matchten nie gegen den echten (dekodierten) gespeicherten Wert. Reine
        // ASCII-Buchstaben/Ziffern sind vom Encoding nicht betroffen, das hat den Bug lange
        // verdeckt (s. Log in handle_login_post).
        static void url_decode(char *s)
        {
            char *dst = s;
            while (*s)
            {
                if (*s == '+')
                {
                    *dst++ = ' ';
                    s++;
                }
                else if (*s == '%' && isxdigit((unsigned char)s[1]) && isxdigit((unsigned char)s[2]))
                {
                    char hex[3] = {s[1], s[2], 0};
                    *dst++ = (char)strtol(hex, nullptr, 16);
                    s += 3;
                }
                else
                {
                    *dst++ = *s++;
                }
            }
            *dst = '\0';
        }

        // Liest das Feld 'name' aus einem application/x-www-form-urlencoded-Text (am Anfang oder direkt
        // nach einem '&', also nie ein Teil eines anderen Feldnamens oder Werts) und dekodiert es.
        // false, wenn das Feld fehlt oder (kodiert) nicht in out passt.
        static bool get_form_field(const char *body, const char *name, char *out, size_t out_len)
        {
            const size_t name_len = strlen(name);
            for (const char *p = body; p && *p;)
            {
                if (strncmp(p, name, name_len) == 0 && p[name_len] == '=')
                {
                    const char *v = p + name_len + 1;
                    const size_t n = strcspn(v, "&");
                    if (n >= out_len) return false;
                    memcpy(out, v, n);
                    out[n] = '\0';
                    url_decode(out);
                    return true;
                }
                p = strchr(p, '&');
                if (p) p++;
            }
            return false;
        }

        static std::string generate_random_token()
        {
            char token[33];
            uint8_t random_bytes[16];
            esp_fill_random(random_bytes, sizeof(random_bytes));

            for (int i = 0; i < 16; i++) {
                snprintf(&token[i*2], 3, "%02x", random_bytes[i]);
            }
            token[32] = '\0';
            return std::string(token);
        }

        // Legt einen neuen Session-Slot fuer 'user' an (verdraengt bei vollem Session-Array den Slot mit
        // der aeltesten Ablaufzeit -- ausreichend fuer die erwartete Nutzerzahl dieses Geraets, kein
        // Grund fuer eine dynamische Datenstruktur).
        std::string create_session(const StoredUser &user)
        {
            xSemaphoreTake(sessions_semaphore, portMAX_DELAY);
            int slot = -1;
            for (size_t i = 0; i < MAX_SESSIONS; i++)
                if (!sessions[i].InUse()) { slot = (int)i; break; }
            if (slot == -1)
            {
                size_t oldest = 0;
                for (size_t i = 1; i < MAX_SESSIONS; i++)
                    if (sessions[i].expiry_us < sessions[oldest].expiry_us) oldest = i;
                slot = (int)oldest;
            }
            sessions[slot].token = generate_random_token();
            sessions[slot].username = user.username;
            sessions[slot].roles = user.roles;
            sessions[slot].expiry_us = esp_timer_get_time() + SESSION_MAX_AGE_US;
            std::string token = sessions[slot].token;
            xSemaphoreGive(sessions_semaphore);
            ESP_LOGI(TAG, "Session created for user '%s' (roles=0x%02x)", user.username.c_str(), user.roles);
            return token;
        }

        static bool extract_session_token(const char *cookie_header, char (&out_token_buf)[33])
        {
            out_token_buf[0] = 0;
            if (!cookie_header) return false;
            const char *session_cookie = strstr(cookie_header, "session=");
            if (!session_cookie) return false;
            session_cookie += 8; // strlen("session=")
            sscanf(session_cookie, "%32s", out_token_buf);
            return out_token_buf[0] != 0;
        }

        // Bei Erfolg: outUsername/outRoles befuellt UND die serverseitige Ablaufzeit des Slots wird
        // verlaengert ("sliding renewal", s. SESSION_MAX_AGE_US) -- Aufrufer, die den Browser ebenfalls
        // laenger eingeloggt halten wollen, muessen zusaetzlich ein frisches Set-Cookie schicken (s.
        // set_session_cookies(), aufgerufen von handle_webmanager_get()/handle_login_post()).
        // Login komplett abgeschaltet (SetAuthenticationDisabled bzw. Begin(..., disable_authentication=true)):
        // jeder Zugriff gilt als Nutzer "anonymous" mit allen Rollen. NUR fuer Geraete in einem
        // vertrauenswuerdigen Netz gedacht.
        bool authenticationDisabled{false};
        static constexpr const char *ANONYMOUS_USERNAME = "anonymous";
        static constexpr uint8_t ALL_ROLES = 0xFF;

        // Gemeinsamer Einstieg fuer alle Endpunkte: liest das Session-Cookie (falls vorhanden) und validiert
        // es; bei abgeschaltetem Login immer erfolgreich.
        bool authenticate_request(httpd_req_t *req, std::string &outUsername, uint8_t &outRoles)
        {
            if (authenticationDisabled)
            {
                outUsername = ANONYMOUS_USERNAME;
                outRoles = ALL_ROLES;
                return true;
            }
            char cookie_buf[256] = {0};
            return httpd_req_get_hdr_value_str(req, "Cookie", cookie_buf, sizeof(cookie_buf)) == ESP_OK &&
                   validate_session_token(cookie_buf, outUsername, outRoles);
        }

        // Fuer HTTP-Endpunkte, die den Zustand des Geraets aendern oder Dateien liefern (OTA,
        // /files, /package): ohne gueltige Session 401. Bei abgeschaltetem Login immer erlaubt.
        bool require_login(httpd_req_t *req)
        {
            std::string username;
            uint8_t roles = 0;
            if (authenticate_request(req, username, roles)) return true;
            ESP_LOGW(TAG, "Rejected %s %s: not logged in", req->method == HTTP_POST ? "POST" : "request", req->uri);
            httpd_resp_send_err(req, HTTPD_401_UNAUTHORIZED, "Login required");
            return false;
        }

        bool validate_session_token(const char *cookie_header, std::string &outUsername, uint8_t &outRoles)
        {
            char token_buf[33];
            if (!extract_session_token(cookie_header, token_buf)) return false;

            xSemaphoreTake(sessions_semaphore, portMAX_DELAY);
            time_t now = esp_timer_get_time();
            bool valid = false;
            for (size_t i = 0; i < MAX_SESSIONS; i++)
            {
                if (sessions[i].InUse() && sessions[i].token == token_buf && now < sessions[i].expiry_us)
                {
                    outUsername = sessions[i].username;
                    outRoles = sessions[i].roles;
                    sessions[i].expiry_us = now + SESSION_MAX_AGE_US;
                    valid = true;
                    break;
                }
            }
            xSemaphoreGive(sessions_semaphore);
            return valid;
        }

        void invalidate_session_by_token(const char *token)
        {
            if (!token || !token[0]) return;
            xSemaphoreTake(sessions_semaphore, portMAX_DELAY);
            for (size_t i = 0; i < MAX_SESSIONS; i++)
                if (sessions[i].InUse() && sessions[i].token == token) sessions[i].token.clear();
            xSemaphoreGive(sessions_semaphore);
            ESP_LOGI(TAG, "Session invalidated");
        }

        // Fuer sofortigen Widerruf bei Passwortaenderung/Loeschen eines Nutzers ("ueberall abmelden") --
        // ohne dafuer bei jeder Session-Validierung zusaetzlich die Nutzerdatei erneut von der SPIFFS-
        // Partition lesen zu muessen (s. Kommentar bei UserRecord.Epoch im Schema).
        void invalidate_all_sessions_for_user(const std::string &username)
        {
            xSemaphoreTake(sessions_semaphore, portMAX_DELAY);
            for (size_t i = 0; i < MAX_SESSIONS; i++)
                if (sessions[i].InUse() && sessions[i].username == username) sessions[i].token.clear();
            xSemaphoreGive(sessions_semaphore);
        }

        // Setzt/erneuert beide Cookies mit einer an SESSION_MAX_AGE_US gekoppelten Lebensdauer, sodass
        // der Browser den Login geraeteuebergreifend merkt und beim naechsten Besuch automatisch (ohne
        // erneute Passwortabfrage) wieder anmeldet, solange das Cookie nicht abgelaufen ist. 'Secure'
        // ist unbedenklich, da dieser Server ausschliesslich ueber HTTPS erreichbar ist (s. main.cc).
        //
        // WICHTIG: httpd_resp_set_hdr() kopiert den value-String NICHT, sondern merkt sich nur den
        // Pointer -- er muss bis zum tatsaechlichen httpd_resp_send()/sendstr() gueltig bleiben (s.
        // Doku in esp_http_server.h). Deshalb schreiben wir hier in Puffer, die der AUFRUFER auf
        // seinem eigenen Stackframe haelt (statt in lokale Puffer dieser Funktion, die nach Rueckkehr
        // ungueltig waeren und von nachfolgenden Aufrufen wie httpd_resp_set_status()/sendstr()
        // ueberschrieben wuerden -- genau das fuehrte zuvor zu einem kaputten Set-Cookie-Header und
        // damit dazu, dass der Login serverseitig erfolgreich war, aber der Browser keine gueltige
        // Session-Cookie erhielt).
        void set_session_cookies(httpd_req_t *req, const std::string &token, const std::string &username,
                                  char (&session_cookie_buf)[160], char (&username_cookie_buf)[160])
        {
            long long maxAgeSeconds = (long long)(SESSION_MAX_AGE_US / 1000000);
            snprintf(session_cookie_buf, sizeof(session_cookie_buf),
                "session=%s; Path=/; Max-Age=%lld; HttpOnly; Secure; SameSite=Strict", token.c_str(), maxAgeSeconds);
            httpd_resp_set_hdr(req, "Set-Cookie", session_cookie_buf);
            snprintf(username_cookie_buf, sizeof(username_cookie_buf),
                "username=%s; Path=/; Max-Age=%lld; Secure; SameSite=Strict", username.c_str(), maxAgeSeconds);
            httpd_resp_set_hdr(req, "Set-Cookie", username_cookie_buf);
        }

        // Fuer Admin-only-Endpunkte: liest+validiert das Session-Cookie und prueft, ob die Rolle gesetzt
        // ist; schreibt bei Misserfolg selbst eine 401/403-Antwort. Rueckgabewert false => Aufrufer muss
        // sofort ESP_FAIL zurueckgeben, Response ist bereits versendet. outUsername ist der zur
        // validierten Session gehoerende Nutzername (fuer Audit-Logging in den Aufrufern) -- ABSICHTLICH
        // NICHT GetCurrentSessionUsername() (das ist der Nutzer der aktuell offenen Websocket-
        // Verbindung, die von diesem HTTP-Request unabhaengig ist).
        bool require_role(httpd_req_t *req, Role required, std::string &outUsername)
        {
            uint8_t roles = 0;
            if (!authenticate_request(req, outUsername, roles))
            {
                httpd_resp_send_err(req, HTTPD_401_UNAUTHORIZED, "Anmeldung erforderlich");
                return false;
            }
            if (!(roles & (uint8_t)required))
            {
                ESP_LOGW(TAG, "User '%s' (roles=0x%02x) lacks required role 0x%02x", outUsername.c_str(), roles, (uint8_t)required);
                httpd_resp_send_err(req, HTTPD_403_FORBIDDEN, "Forbidden");
                return false;
            }
            return true;
        }

        // Client kann das "session"-Cookie NICHT selbst per document.cookie loeschen, weil es
        // HttpOnly gesetzt ist (bewusst, s. handle_login_post -- schuetzt vor Diebstahl per XSS) --
        // das war bislang der einzige Ort, an dem "abgemeldet" versucht wurde (rein clientseitig,
        // s. app_controller.ts), wirkungslos: das Cookie blieb gueltig, ein Reload auf "/" zeigte
        // wieder die (weiterhin authentifizierte) SPA statt der Login-Maske. Einziger Weg, ein
        // HttpOnly-Cookie zu loeschen: der Server selbst schickt ein neues Set-Cookie mit
        // abgelaufenem Datum.
        esp_err_t handle_logout_post(httpd_req_t *req)
        {
            ESP_LOGI(TAG, "Logout requested");
            char cookie_buf[256] = {0};
            if (httpd_req_get_hdr_value_str(req, "Cookie", cookie_buf, sizeof(cookie_buf)) == ESP_OK)
            {
                char token_buf[33];
                if (extract_session_token(cookie_buf, token_buf)) invalidate_session_by_token(token_buf);
            }
            httpd_resp_set_hdr(req, "Set-Cookie", "session=; Path=/; HttpOnly; Secure; SameSite=Strict; Expires=Thu, 01 Jan 1970 00:00:00 GMT");
            httpd_resp_set_hdr(req, "Set-Cookie", "username=; Path=/; Secure; SameSite=Strict; Expires=Thu, 01 Jan 1970 00:00:00 GMT");
            httpd_resp_set_status(req, "303 See Other");
            httpd_resp_set_hdr(req, "Location", "/");
            httpd_resp_sendstr(req, "");
            return ESP_OK;
        }

        // --- Admin-only Nutzerverwaltung (Role::Admin) -----------------------------------------------
        // Bewusst schlicht (text/plain, kein JSON-Parser im Projekt, form-urlencoded wie /login) statt
        // einer grafischen Oberflaeche -- kann bei Bedarf spaeter um eine SPA-Seite ergaenzt werden.

        esp_err_t handle_admin_users_get(httpd_req_t *req)
        {
            std::string adminUsername;
            if (!require_role(req, Role::Admin, adminUsername)) return ESP_FAIL;
            httpd_resp_set_type(req, "text/plain; charset=utf-8");
            for (auto &name : list_usernames())
            {
                StoredUser u;
                if (!load_user(name, u)) continue;
                char line[128];
                snprintf(line, sizeof(line), "%s\troles=0x%02x\n", u.username.c_str(), u.roles);
                httpd_resp_sendstr_chunk(req, line);
            }
            httpd_resp_sendstr_chunk(req, nullptr);
            return ESP_OK;
        }

        // Legt einen Nutzer an oder aktualisiert ihn (Passwort + Rollen werden dabei immer komplett
        // ersetzt). Formular-Felder wie bei /login: username, password, roles (kommasepariert aus
        // Admin/Operator/Viewer, z.B. "Admin,Operator"; leer/fehlend => Viewer).
        esp_err_t handle_admin_users_post(httpd_req_t *req)
        {
            std::string adminUsername;
            if (!require_role(req, Role::Admin, adminUsername)) return ESP_FAIL;

            char buf[256] = {0};
            size_t recv_len = httpd_req_recv(req, buf, sizeof(buf) - 1);
            if (recv_len <= 0) { httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid request"); return ESP_FAIL; }

            char username[64] = {0}, password[64] = {0}, roles_str[64] = {0};
            char *user_ptr = strstr(buf, "username=");
            char *pass_ptr = strstr(buf, "password=");
            char *roles_ptr = strstr(buf, "roles=");
            if (!user_ptr || !pass_ptr) { httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Missing username/password"); return ESP_FAIL; }
            user_ptr += 9; pass_ptr += 9;
            sscanf(user_ptr, "%63[^&]", username);
            sscanf(pass_ptr, "%63[^&]", password);
            url_decode(username);
            url_decode(password);
            if (roles_ptr) { roles_ptr += 6; sscanf(roles_ptr, "%63[^&]", roles_str); url_decode(roles_str); }

            if (!is_valid_username(username)) { httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid username (only a-zA-Z0-9_- allowed)"); return ESP_FAIL; }
            if (strlen(password) < 8) { httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Password too short (min. 8 characters)"); return ESP_FAIL; }

            uint8_t roles = parse_roles_csv(roles_str);

            StoredUser existing;
            bool existed = load_user(username, existing);
            if (existed && (existing.roles & (uint8_t)Role::Admin) && !(roles & (uint8_t)Role::Admin) && count_admins() <= 1)
            {
                httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Cannot remove the Admin role from the last remaining admin user");
                return ESP_FAIL;
            }

            StoredUser user;
            user.username = username;
            user.salt = generate_salt_hex();
            user.passwordHash = hash_password(user.salt, password);
            user.roles = roles;
            user.epoch = existed ? existing.epoch + 1 : 0;
            if (!save_user(user)) { httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Failed to save user"); return ESP_FAIL; }
            if (existed) invalidate_all_sessions_for_user(username); // Passwort/Rollen geaendert -> bestehende Sessions dieses Nutzers verwerfen
            ESP_LOGI(TAG, "Admin '%s': user '%s' %s (roles=0x%02x)", adminUsername.c_str(), username, existed ? "updated" : "created", roles);
            httpd_resp_sendstr(req, "OK");
            return ESP_OK;
        }

        esp_err_t handle_admin_users_delete_post(httpd_req_t *req)
        {
            std::string adminUsername;
            if (!require_role(req, Role::Admin, adminUsername)) return ESP_FAIL;

            char buf[128] = {0};
            size_t recv_len = httpd_req_recv(req, buf, sizeof(buf) - 1);
            if (recv_len <= 0) { httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid request"); return ESP_FAIL; }
            char username[64] = {0};
            char *user_ptr = strstr(buf, "username=");
            if (!user_ptr) { httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Missing username"); return ESP_FAIL; }
            user_ptr += 9;
            sscanf(user_ptr, "%63[^&]", username);
            url_decode(username);

            StoredUser target;
            if (load_user(username, target) && (target.roles & (uint8_t)Role::Admin) && count_admins() <= 1)
            {
                httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Cannot delete the last remaining admin user");
                return ESP_FAIL;
            }
            if (!delete_user(username)) { httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "User not found"); return ESP_FAIL; }
            invalidate_all_sessions_for_user(username);
            ESP_LOGI(TAG, "Admin '%s': user '%s' deleted", adminUsername.c_str(), username);
            httpd_resp_sendstr(req, "OK");
            return ESP_OK;
        }

        // Eigenes Kennwort aendern (Dialog "Kennwort aendern" der Web-UI). Felder (form-urlencoded):
        // current = aktuelles Kennwort, new = neues Kennwort (8..63 Zeichen). Ziel ist der angemeldete
        // Nutzer; bei abgeschaltetem Login der Admin aus Begin() -- so laesst sich das gespeicherte Kennwort
        // auch dann setzen und gilt, sobald der Login wieder eingeschaltet ist. Das aktuelle Kennwort wird
        // immer geprueft, wenn der Nutzer schon gespeichert ist. Danach sind alle Sessions des Nutzers
        // ungueltig ("ueberall abmelden"); der aufrufende Browser bekommt gleich eine neue.
        // Antwort: 200 "OK", sonst 400/401/403/500 mit einer deutschen Meldung fuer den Dialog.
        esp_err_t handle_account_password_post(httpd_req_t *req)
        {
            std::string username;
            uint8_t roles = 0;
            if (!authenticate_request(req, username, roles))
            {
                httpd_resp_send_err(req, HTTPD_401_UNAUTHORIZED, "Anmeldung erforderlich");
                return ESP_FAIL;
            }
            if (authenticationDisabled)
            {
                username = bootstrap_admin_username;
                roles = (uint8_t)Role::Admin;
            }

            // kodiert bis zu 3 Byte je Zeichen: 2 x 63 Zeichen passen sicher hinein
            char buf[512] = {0};
            if (req->content_len == 0 || req->content_len >= sizeof(buf))
            {
                httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Ungültige Anfrage");
                return ESP_FAIL;
            }
            size_t got = 0;
            int timeouts = 0;
            while (got < req->content_len)
            {
                int r = httpd_req_recv(req, buf + got, req->content_len - got);
                if (r == HTTPD_SOCK_ERR_TIMEOUT && ++timeouts <= 3) continue;
                if (r <= 0)
                {
                    httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Ungültige Anfrage");
                    return ESP_FAIL;
                }
                got += (size_t)r;
            }
            buf[got] = '\0';

            char current[200] = {0}, newPassword[200] = {0};
            if (!get_form_field(buf, "new", newPassword, sizeof(newPassword)))
            {
                httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Das neue Kennwort fehlt.");
                return ESP_FAIL;
            }
            get_form_field(buf, "current", current, sizeof(current)); // darf fehlen, solange der Nutzer nicht gespeichert ist
            const size_t len = strlen(newPassword);
            if (len < 8)
            {
                httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Das neue Kennwort braucht mindestens 8 Zeichen.");
                return ESP_FAIL;
            }
            if (len > 63) // mehr nimmt /login nicht an
            {
                httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Das neue Kennwort darf höchstens 63 Zeichen haben.");
                return ESP_FAIL;
            }

            StoredUser user;
            const bool existed = load_user(username, user);
            if (existed && !constant_time_equals(hash_password(user.salt, current), user.passwordHash))
            {
                ESP_LOGW(TAG, "Password change for user '%s' rejected: wrong current password", username.c_str());
                httpd_resp_send_err(req, HTTPD_403_FORBIDDEN, "Das aktuelle Kennwort ist falsch.");
                return ESP_FAIL;
            }
            if (!existed)
            {
                user.username = username;
                user.roles = roles;
                user.epoch = 0;
            }
            else
            {
                user.epoch++;
            }
            user.salt = generate_salt_hex();
            user.passwordHash = hash_password(user.salt, newPassword);
            if (!save_user(user))
            {
                httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Das Kennwort konnte nicht gespeichert werden.");
                return ESP_FAIL;
            }
            invalidate_all_sessions_for_user(username);
            ESP_LOGI(TAG, "User '%s' changed the password%s", username.c_str(), authenticationDisabled ? " (login currently disabled)" : "");

            char session_cookie_buf[160];
            char username_cookie_buf[160];
            if (!authenticationDisabled)
            {
                std::string token = create_session(user);
                set_session_cookies(req, token, user.username, session_cookie_buf, username_cookie_buf);
            }
            httpd_resp_set_type(req, "text/plain; charset=utf-8");
            httpd_resp_sendstr(req, "OK");
            return ESP_OK;
        }

        esp_err_t handle_login_form(httpd_req_t *req)
        {
            const char *html = 
                "<!DOCTYPE html>"
                "<html lang='de'>"
                "<head>"
                "<meta charset='UTF-8'>"
                "<meta name='viewport' content='width=device-width, initial-scale=1.0'>"
                "<title>Webmanager Login</title>"
                "<link href='https://fonts.googleapis.com/css?family=Dosis:400,700' rel='stylesheet'>"
                "<style>"
                ":root { --blue-rich: #0066cc; --blue-4: hsl(211, 39%, 44%); --main-white: #f2f2f2; }"
                "*{margin:0;padding:0;box-sizing:border-box;}"
                "body { font-family: 'Dosis', sans-serif; display: flex; justify-content: center; align-items: center; min-height: 100vh; background: linear-gradient(135deg, var(--blue-4) 0%, var(--blue-rich) 100%); padding: 20px; }"
                ".login-container { background: var(--main-white); padding: 3rem 2rem; border-radius: 8px; box-shadow: 0 10px 40px rgba(0,0,0,0.2); width: 100%; max-width: 420px; }"
                "h1 { text-align: center; color: var(--blue-rich); margin-bottom: 2rem; font-size: 28px; font-weight: 700; }"
                ".form-group { margin-bottom: 1.5rem; }"
                "label { display: block; margin-bottom: 0.6rem; color: #333; font-weight: 500; font-size: 14px; }"
                "input[type='text'], input[type='password'] { width: 100%; padding: 0.75rem 1rem; border: 1px solid #ddd; border-radius: 4px; font-size: 14px; font-family: 'Dosis', sans-serif; transition: border-color 0.2s ease-out, box-shadow 0.2s ease-out; }"
                "input[type='text']:focus, input[type='password']:focus { outline: none; border-color: var(--blue-rich); box-shadow: 0 0 5px rgba(0, 102, 204, 0.3); }"
                "button { width: 100%; padding: 0.75rem; background: var(--blue-rich); color: white; border: none; border-radius: 4px; font-size: 14px; font-weight: 700; font-family: 'Dosis', sans-serif; cursor: pointer; transition: background-color 0.2s ease-out, transform 0.1s ease-out; }"
                "button:hover { background: var(--blue-4); }"
                "button:active { transform: scale(0.98); }"
                ".error { color: #dc3545; text-align: center; margin-bottom: 1rem; font-weight: 500; }"
                "@media (max-width: 480px) { .login-container { padding: 2rem 1.5rem; } h1 { font-size: 24px; } input { font-size: 16px; } }"
                "</style>"
                "</head>"
                "<body>"
                "<div class='login-container'>"
                "<h1>Webmanager Login</h1>"
                "<form method='POST' action='/login'>"
                "<div class='form-group'>"
                "<label for='username'>Benutzername:</label>"
                "<input type='text' id='username' name='username' autocomplete='username' required autofocus>"
                "</div>"
                "<div class='form-group'>"
                "<label for='password'>Kennwort:</label>"
                "<input type='password' id='password' name='password' autocomplete='current-password' required>"
                "</div>"
                "<button type='submit'>Anmelden</button>"
                "</form>"
                "</div>"
                "</body>"
                "</html>";
            
            httpd_resp_set_type(req, "text/html; charset=utf-8");
            httpd_resp_sendstr(req, html);
            return ESP_OK;
        }

        // Ziel nach erfolgreichem Login: der Pfad aus dem Referer (die Seite mit dem Login-Formular;
        // bei gleichem Ursprung schickt der Browser die volle URL). Nur der Pfad wird uebernommen, nie
        // Host/Schema - so kann der Referer nicht auf eine fremde Seite umlenken. Sonst und bei
        // ungewoehnlichen Zeichen: "/".
        static void login_return_path(httpd_req_t *req, char *out, size_t out_len)
        {
            strlcpy(out, "/", out_len);
            char referer[160];
            if (httpd_req_get_hdr_value_str(req, "Referer", referer, sizeof(referer)) != ESP_OK)
                return;
            const char *p = strstr(referer, "://");
            if (!p)
                return;
            p = strchr(p + 3, '/');  // Beginn des Pfads hinter dem Host
            if (!p || p[1] == '/' || strncmp(p, "/login", 6) == 0)
                return;
            size_t n = 0;
            for (; p[n] != '\0' && p[n] != '?' && p[n] != '#'; n++)
            {
                const char c = p[n];
                const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '/' || c == '-' || c == '_' || c == '.';
                if (!ok || n + 1 >= out_len)
                    return;
            }
            memcpy(out, p, n);
            out[n] = '\0';
        }

        esp_err_t handle_login_post(httpd_req_t *req)
        {
            char buf[256] = {0};
            size_t recv_len = httpd_req_recv(req, buf, sizeof(buf) - 1);
            if (recv_len <= 0) {
                httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid request");
                return ESP_FAIL;
            }

            char username[64] = {0};
            char password[64] = {0};

            // Parse form data: username=...&password=...
            char *user_ptr = strstr(buf, "username=");
            char *pass_ptr = strstr(buf, "password=");

            if (!user_ptr || !pass_ptr) {
                httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Missing credentials");
                return ESP_FAIL;
            }

            user_ptr += 9; // strlen("username=")
            pass_ptr += 9; // strlen("password=")

            sscanf(user_ptr, "%63[^&]", username);
            sscanf(pass_ptr, "%63[^&]", password);
            url_decode(username);
            url_decode(password);
            ESP_LOGI(TAG, "Login attempt for user '%s' (password length %d after url-decode)", username, (int)strlen(password));

            // Validate credentials against the user store (/spiffs/users/<username>.bin)
            StoredUser user;
            if (validate_credentials_and_load(username, password, user)) {
                ESP_LOGI(TAG, "Login successful for user '%s'", username);
                std::string token = create_session(user);
                char session_cookie_buf[160];
                char username_cookie_buf[160];
                set_session_cookies(req, token, user.username, session_cookie_buf, username_cookie_buf);
                // Zurueck auf die Seite, auf der das Login-Formular erschien (z. B. /mobil, auch als
                // installierte App), statt immer auf "/".
                char location[96];
                login_return_path(req, location, sizeof(location));
                httpd_resp_set_status(req, "303 See Other");
                httpd_resp_set_hdr(req, "Location", location);
                httpd_resp_sendstr(req, "");
                return ESP_OK;
            }

            ESP_LOGW(TAG, "Login failed for user '%s'", username);
            httpd_resp_set_type(req, "text/html; charset=utf-8");
            httpd_resp_sendstr(req, 
                "<!DOCTYPE html>"
                "<html lang='de'>"
                "<head>"
                "<meta charset='UTF-8'>"
                "<meta name='viewport' content='width=device-width, initial-scale=1.0'>"
                "<link href='https://fonts.googleapis.com/css?family=Dosis:400,700' rel='stylesheet'>"
                "<style>"
                ":root { --blue-rich: #0066cc; --blue-4: hsl(211, 39%, 44%); --main-white: #f2f2f2; }"
                "*{margin:0;padding:0;box-sizing:border-box;}"
                "body { font-family: 'Dosis', sans-serif; display: flex; justify-content: center; align-items: center; min-height: 100vh; background: linear-gradient(135deg, var(--blue-4) 0%, var(--blue-rich) 100%); padding: 20px; }"
                ".error-container { background: var(--main-white); padding: 3rem 2rem; border-radius: 8px; box-shadow: 0 10px 40px rgba(0,0,0,0.2); width: 100%; max-width: 420px; text-align: center; }"
                "h2 { color: #dc3545; margin-bottom: 1rem; font-size: 24px; font-weight: 700; }"
                "p { color: #666; margin-bottom: 2rem; font-size: 14px; }"
                "a { text-decoration: none; }"
                "button { padding: 0.75rem 2rem; background: var(--blue-rich); color: white; border: none; border-radius: 4px; font-size: 14px; font-weight: 700; font-family: 'Dosis', sans-serif; cursor: pointer; transition: background-color 0.2s ease-out; }"
                "button:hover { background: var(--blue-4); }"
                "</style>"
                "</head>"
                "<body>"
                "<div class='error-container'>"
                "<h2>Authentifizierung fehlgeschlagen</h2>"
                "<p>Benutzername oder Kennwort ist ungültig.</p>"
                "<a href='/'><button>Zurück zum Login</button></a>"
                "</div>"
                "</body>"
                "</html>");
            return ESP_OK;
        }

        // Liefert die Web-UI aus: die aus dem Stationspaket, falls aktiv, sonst die in die Firmware
        // eingebaute. Das Cookie "webui" sagt der Seite, welche Version sie ist; nach dem
        // (Wieder-)Verbinden vergleicht sie es mit GET /webui/version und laedt sich bei Abweichung neu.
        esp_err_t send_webui(httpd_req_t *req)
        {
            snprintf(webUiCookie, sizeof(webUiCookie), "webui=%s; Path=/; SameSite=Strict", webUiVersion);
            httpd_resp_set_hdr(req, "Set-Cookie", webUiCookie);
            httpd_resp_set_hdr(req, "Cache-Control", "no-store");
            httpd_resp_set_type(req, "text/html");
            httpd_resp_set_hdr(req, "Content-Encoding", "br");
            if (packagedWebUiActive)
            {
                std::string path = stationDir + "/webui.br";
                FILE *fd = fopen(path.c_str(), "r");
                if (fd)
                {
                    size_t n;
                    while ((n = fread(http_buffer, 1, HTTP_BUFFER_SIZE, fd)) > 0)
                    {
                        if (httpd_resp_send_chunk(req, (const char *)http_buffer, n) != ESP_OK)
                        {
                            fclose(fd);
                            return ESP_FAIL;
                        }
                    }
                    fclose(fd);
                    return httpd_resp_send_chunk(req, nullptr, 0);
                }
                ESP_LOGE(TAG, "%s not readable, falling back to built-in web UI", path.c_str());
                packagedWebUiActive = false;
                strcpy(webUiVersion, "builtin");
            }
            return httpd_resp_send(req, webmanager_html_br_start, webmanager_html_br_length);
        }

        esp_err_t handle_webui_version_get(httpd_req_t *req)
        {
            httpd_resp_set_type(req, "text/plain");
            httpd_resp_set_hdr(req, "Cache-Control", "no-store");
            return httpd_resp_sendstr(req, webUiVersion);
        }

        static void hex_of(const uint8_t *bytes, size_t n, char *out)
        {
            static const char *digits = "0123456789abcdef";
            for (size_t i = 0; i < n; i++)
            {
                out[2 * i] = digits[bytes[i] >> 4];
                out[2 * i + 1] = digits[bytes[i] & 0x0F];
            }
            out[2 * n] = 0;
        }

        // SHA-256 ueber einen Bereich einer offenen Datei
        bool sha256_of_file_range(FILE *fd, uint32_t offset, uint32_t size, uint8_t out[32])
        {
            if (fseek(fd, offset, SEEK_SET) != 0) return false;
            mbedtls_md_context_t ctx;
            mbedtls_md_init(&ctx);
            bool ok = mbedtls_md_setup(&ctx, mbedtls_md_info_from_type(MBEDTLS_MD_SHA256), 0) == 0 && mbedtls_md_starts(&ctx) == 0;
            while (ok && size > 0)
            {
                size_t n = fread(http_buffer, 1, std::min<size_t>(size, HTTP_BUFFER_SIZE), fd);
                if (n == 0) { ok = false; break; }
                ok = mbedtls_md_update(&ctx, http_buffer, n) == 0;
                size -= n;
            }
            ok = ok && mbedtls_md_finish(&ctx, out) == 0;
            mbedtls_md_free(&ctx);
            return ok;
        }

        // Liest und prueft ein Paket. Bei Erfolg: Kopf und Abschnitt der Web-UI.
        station_package::CheckResult read_package(const char *path, station_package::PackageHeader &h, station_package::PackageSection &webui, bool verifyChecksums)
        {
            using namespace station_package;
            struct stat st;
            if (stat(path, &st) != 0) return CheckResult::BAD_LAYOUT;
            FILE *fd = fopen(path, "r");
            if (!fd) return CheckResult::BAD_LAYOUT;
            PackageSection sections[MAX_SECTIONS];
            CheckResult r = CheckResult::BAD_LAYOUT;
            if (fread(&h, 1, sizeof(h), fd) == sizeof(h) && memcmp(h.magic, MAGIC, sizeof(MAGIC)) == 0 && h.sectionCount <= MAX_SECTIONS &&
                fread(sections, sizeof(PackageSection), h.sectionCount, fd) == h.sectionCount)
            {
                r = CheckHeader(h, sections, (uint32_t)st.st_size, stationNodeId, stationCompatId);
            }
            else if (memcmp(h.magic, MAGIC, sizeof(MAGIC)) != 0)
            {
                r = CheckResult::BAD_MAGIC;
            }
            bool foundWebUi = false;
            for (uint16_t i = 0; r == CheckResult::OK && i < h.sectionCount; i++)
            {
                if (verifyChecksums)
                {
                    uint8_t sha[32];
                    if (!sha256_of_file_range(fd, sections[i].offset, sections[i].size, sha) || memcmp(sha, sections[i].sha256, 32) != 0)
                    {
                        ESP_LOGE(TAG, "Package section %u: checksum mismatch", i);
                        r = CheckResult::BAD_LAYOUT;
                    }
                }
                if (sections[i].type == (uint16_t)SectionType::WEBUI_HTML_BR)
                {
                    webui = sections[i];
                    foundWebUi = true;
                }
            }
            fclose(fd);
            if (r == CheckResult::OK && !foundWebUi) r = CheckResult::BAD_LAYOUT;
            return r;
        }

        bool copy_file_range(const char *src, uint32_t offset, uint32_t size, const char *dst)
        {
            FILE *in = fopen(src, "r");
            if (!in) return false;
            FILE *out = fopen(dst, "w");
            bool ok = out != nullptr && fseek(in, offset, SEEK_SET) == 0;
            while (ok && size > 0)
            {
                size_t n = fread(http_buffer, 1, std::min<size_t>(size, HTTP_BUFFER_SIZE), in);
                ok = n > 0 && fwrite(http_buffer, 1, n, out) == n;
                size -= n;
            }
            if (out) fclose(out);
            fclose(in);
            if (!ok) unlink(dst);
            return ok;
        }

        // Setzt die Version der (bereits nach webui.br kopierten) Web-UI aus dem Paket und schaltet auf sie um.
        void activate_webui(const station_package::PackageSection &webui)
        {
            char hex[65];
            hex_of(webui.sha256, 8, hex);
            strcpy(webUiVersion, hex);
            packagedWebUiActive = true;
        }

        esp_err_t handle_package_post(httpd_req_t *req)
        {
            using namespace station_package;
            if (!require_login(req)) return ESP_FAIL;
            constexpr size_t MAX_PACKAGE_SIZE = 512 * 1024;
            if (req->content_len < sizeof(PackageHeader) || req->content_len > MAX_PACKAGE_SIZE)
            {
                httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Paketgroesse ungueltig");
                return ESP_FAIL;
            }
            std::string tmp = stationDir + "/package.tmp";
            FILE *fd = fopen(tmp.c_str(), "w");
            if (!fd)
            {
                httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Speicher nicht beschreibbar");
                return ESP_FAIL;
            }
            size_t remaining = req->content_len;
            int timeouts = 0;
            while (remaining > 0)
            {
                int n = httpd_req_recv(req, (char *)http_buffer, std::min(remaining, HTTP_BUFFER_SIZE));
                if (n == HTTPD_SOCK_ERR_TIMEOUT && ++timeouts <= 5) continue;
                if (n <= 0 || fwrite(http_buffer, 1, n, fd) != (size_t)n)
                {
                    fclose(fd);
                    unlink(tmp.c_str());
                    httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Fehler beim Empfang des Pakets");
                    return ESP_FAIL;
                }
                remaining -= n;
            }
            fclose(fd);

            PackageHeader h{};
            PackageSection webui{};
            CheckResult r = read_package(tmp.c_str(), h, webui, true);
            if (r != CheckResult::OK)
            {
                unlink(tmp.c_str());
                ESP_LOGW(TAG, "Package rejected: %s", ToString(r));
                httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, ToString(r));
                return ESP_FAIL;
            }
            // Erst die neue Web-UI vollstaendig schreiben, dann umschalten: ein Abbruch laesst das alte Paket aktiv
            std::string webuiTmp = stationDir + "/webui.tmp", webuiPath = stationDir + "/webui.br", pkgPath = stationDir + "/station.pkg";
            if (!copy_file_range(tmp.c_str(), webui.offset, webui.size, webuiTmp.c_str()))
            {
                unlink(tmp.c_str());
                httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Weboberflaeche konnte nicht gespeichert werden");
                return ESP_FAIL;
            }
            packagedWebUiActive = false; // waehrend des Umbenennens die eingebaute ausliefern
            unlink(webuiPath.c_str());
            unlink(pkgPath.c_str());
            if (rename(webuiTmp.c_str(), webuiPath.c_str()) != 0 || rename(tmp.c_str(), pkgPath.c_str()) != 0)
            {
                strcpy(webUiVersion, "builtin");
                httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Paket konnte nicht aktiviert werden");
                return ESP_FAIL;
            }
            activate_webui(webui);
            char label[sizeof(h.label) + 1]{};
            memcpy(label, h.label, sizeof(h.label));
            ESP_LOGI(TAG, "Station package activated: %s, web UI %s", label, webUiVersion);
            // Enthaelt das Paket mehr als die Web-UI (Stationskonfiguration), wertet die Anwendung das
            // beim Start aus -> Neustart. Sonst genuegt es, die Seite neu zu laden.
            const bool restart = h.sectionCount > 1;
            char answer[160];
            snprintf(answer, sizeof(answer), "Stationspaket aktiv: %s (Web-UI %s)%s", label, webUiVersion, restart ? " - Neustart (restarting)" : "");
            httpd_resp_sendstr(req, answer);
            if (restart)
            {
                static esp_timer_handle_t restartTimer{nullptr};
                if (!restartTimer)
                {
                    esp_timer_create_args_t args{};
                    args.callback = [](void *) { esp_restart(); };
                    args.name = "pkg_restart";
                    esp_timer_create(&args, &restartTimer);
                }
                esp_timer_start_once(restartTimer, 1500 * 1000);
                return ESP_OK;
            }
            // Offene Seite trennen: sie verbindet sich neu, vergleicht die Version und laedt sich neu
            close_active_websocket_before_ap_shutdown();
            return ESP_OK;
        }

    public:
        // Schaltet das Stationspaket ein (s. station_package.hh). Vor RegisterHTTPDHandlers aufrufen.
        // compatIdHex: 64 Hex-Zeichen (STATION_COMPAT_ID der Firmware). dir: Verzeichnis eines
        // eingehaengten Dateisystems (z. B. "/spiffs"). Ein vorhandenes Paket, das nicht (mehr) zur
        // Firmware passt (z. B. nach einem OTA-Update mit anderem Hausmodell), wird verworfen -- dann
        // gilt die eingebaute Web-UI.
        esp_err_t EnableStationPackage(const char *nodeId, const char *compatIdHex, const char *dir)
        {
            if (!station_package::ParseHex32(compatIdHex, stationCompatId))
            {
                ESP_LOGE(TAG, "EnableStationPackage: invalid compat id");
                return ESP_ERR_INVALID_ARG;
            }
            strlcpy(stationNodeId, nodeId, sizeof(stationNodeId));
            stationDir = dir;
            stationPackageEnabled = true;

            std::string pkgPath = stationDir + "/station.pkg", webuiPath = stationDir + "/webui.br";
            station_package::PackageHeader h{};
            station_package::PackageSection webui{};
            struct stat st;
            auto r = read_package(pkgPath.c_str(), h, webui, false);
            if (r == station_package::CheckResult::OK && stat(webuiPath.c_str(), &st) == 0 && (uint32_t)st.st_size == webui.size)
            {
                activate_webui(webui);
                ESP_LOGI(TAG, "Station package found, serving packaged web UI %s", webUiVersion);
            }
            else
            {
                if (stat(pkgPath.c_str(), &st) == 0)
                {
                    ESP_LOGW(TAG, "Station package discarded (%s), serving built-in web UI", station_package::ToString(r));
                    unlink(pkgPath.c_str());
                }
                unlink(webuiPath.c_str());
            }
            return ESP_OK;
        }

    protected:
        esp_err_t handle_webmanager_get(httpd_req_t *req)
        {
            if (authenticationDisabled)
            {
                // Kein Login: SPA direkt ausliefern; das (nicht-HttpOnly) username-Cookie zeigt die UI im Kopf an.
                httpd_resp_set_hdr(req, "Set-Cookie", "username=anonymous; Path=/; Secure; SameSite=Strict");
                return send_webui(req);
            }
            // Check for valid session cookie
            char cookie_buf[256] = {0};
            if (httpd_req_get_hdr_value_str(req, "Cookie", cookie_buf, sizeof(cookie_buf)) == ESP_OK)
            {
                std::string username;
                uint8_t roles = 0;
                if (validate_session_token(cookie_buf, username, roles))
                {
                    ESP_LOGI(TAG, "User '%s' authenticated via session token", username.c_str());
                    // Sliding renewal: bei jedem Seitenaufruf ein frisches Set-Cookie, damit der Browser
                    // den Login effektiv dauerhaft merkt, solange er regelmaessig genutzt wird (s.
                    // set_session_cookies()).
                    char token_buf[33];
                    extract_session_token(cookie_buf, token_buf);
                    char session_cookie_buf[160];
                    char username_cookie_buf[160];
                    set_session_cookies(req, token_buf, username, session_cookie_buf, username_cookie_buf);
                    return send_webui(req);
                }
            }

            // No valid session: show login form
            ESP_LOGI(TAG, "Showing login form (no valid session)");
            return handle_login_form(req);
        }


        // "Template method" fuer den generischen Teil von Begin(). Wird von den Begin()-Methoden
        // der abgeleiteten Klassen aufgerufen, nachdem diese ihre eigenen Parameter verarbeitet
        // haben. Reihenfolge ist bewusst identisch zur fruheren monolithischen Begin()-Methode:
        //   Bootstrap-Admin -> netif/Event-Loop -> IP_EVENT -> BringUpNetwork() -> Hostname/mDNS
        //   -> SNTP -> StartNetworkStateMachine() -> Plugin-OnBegin
        esp_err_t BeginBase(const char *hostname, std::vector<iWebmanagerPlugin *> *plugins, bool init_netif_and_create_event_loop, const char *auth_username_param, const char *auth_password_param)
        {
            this->hostname = hostname;
            this->bootstrap_admin_username = auth_username_param;
            this->bootstrap_admin_password = auth_password_param;
            bootstrap_default_admin_if_no_admin();

            if (sessions_semaphore != nullptr)
            {
                ESP_LOGE(TAG, "webmanager already started. Exiting 'Begin'-method");
                return ESP_FAIL;
            }
            sessions_semaphore = xSemaphoreCreateBinary();
            xSemaphoreGive(sessions_semaphore);

            if (init_netif_and_create_event_loop)
            {
                ESP_ERROR_CHECK(esp_netif_init());
                // Manche HALs (z.B. hal_sensactHsNano3.hh fuer den W5500-Ethernet-Anschluss) rufen
                // esp_event_loop_create_default() bereits vor Begin() auf. esp_netif_init() ist
                // idempotent, esp_event_loop_create_default() dagegen nicht (liefert
                // ESP_ERR_INVALID_STATE bei einem zweiten Aufruf) -- das ist hier kein Fehler.
                esp_err_t err = esp_event_loop_create_default();
                if (err != ESP_OK && err != ESP_ERR_INVALID_STATE)
                {
                    ESP_ERROR_CHECK(err);
                }
            }

            this->plugins = plugins;

            ESP_ERROR_CHECK(esp_event_handler_instance_register(IP_EVENT, ESP_EVENT_ANY_ID, [](void *arg, esp_event_base_t event_base, int32_t event_id, void *event_data)
                                                                { static_cast<webmanager::aWebmanagerBase *>(arg)->ip_event_handler(event_base, event_id, event_data); }, this, nullptr));

            esp_err_t ret = BringUpNetwork();
            if (ret != ESP_OK)
            {
                ESP_LOGE(TAG, "BringUpNetwork() failed with %s. Exiting 'Begin'-method", esp_err_to_name(ret));
                return ret;
            }

            esp_netif_t *primary = GetPrimaryNetif();
            if (primary)
            {
                ESP_ERROR_CHECK(esp_netif_set_hostname(primary, hostname));
            }

            ESP_ERROR_CHECK(mdns_init());
            ESP_ERROR_CHECK(mdns_hostname_set(hostname));
            const char *MDNS_INSTANCE = "ESP32_MDNS_INSTANCE";
            ESP_ERROR_CHECK(mdns_instance_name_set(MDNS_INSTANCE));

            // SNTP (simple network time protocol) client and start it, when we got an IP address (see event handler)
            esp_sntp_setoperatingmode(SNTP_OPMODE_POLL);
            esp_sntp_set_sync_mode(SNTP_SYNC_MODE_IMMED);
            esp_sntp_setservername(0, "pool.ntp.org");
            esp_sntp_set_time_sync_notification_cb([](struct timeval *tv)
                                                   { webmanager::aWebmanagerBase::instance->sntp_handler(); });
            setenv("TZ", "CET-1CEST,M3.5.0,M10.5.0/3", 1); // Germany
            tzset();

            StartNetworkStateMachine();

            for (const auto &i : *this->plugins)
            {
                i->OnBegin(this);
            }
            return ESP_OK;
        }

    public:
        // Schaltet den Login ab (s. authenticationDisabled). Vor dem Start des HTTP-Servers aufrufen.
        void SetAuthenticationDisabled(bool disabled)
        {
            authenticationDisabled = disabled;
            if (disabled) ESP_LOGW(TAG, "Authentication is DISABLED -- everybody with network access has full control!");
        }

        virtual ~aWebmanagerBase() { delete[] http_buffer; }

        // Fuer Aufrufer, die nur wissen wollen "die eine, geraeteweite Webmanager-Instanz" (z.B.
        // Health-Monitoring in nodemaster.hh), unabhaengig davon, ob main.cc webmanager::M oder
        // webmanager_eth_only::M instanziiert hat. Liefert nullptr, solange keine konkrete Klasse
        // ihren Konstruktor durchlaufen hat.
        static aWebmanagerBase *GetActiveInstance() { return instance; }

        // --- Von der konkreten Klasse beizusteuernde Netzwerk-Anbindung ------------------------

        // Netif(s) anlegen/finden und den darunterliegenden Protokoll-Stack initialisieren -- aber
        // noch KEINE Verbindung aufbauen (das passiert in StartNetworkStateMachine()).
        virtual esp_err_t BringUpNetwork() = 0;

        // Verbindungsaufbau anstossen (WLAN: esp_wifi_start()/AP-Fallback/connect). Fuer bereits
        // von aussen hochgebrachte Netze (Ethernet) ein No-Op.
        virtual void StartNetworkStateMachine() {}

        // Das netif, dessen Hostname/IP-Adresse dieses Geraet nach aussen repraesentiert.
        virtual esp_netif_t *GetPrimaryNetif() = 0;

        // Einheitliche Netzwerk-Statusabfrage fuer Aufrufer, die nur einen aWebmanagerBase* haben
        // (z.B. Health-Monitoring): WLAN -> STA verbunden, Ethernet -> Link/netif up.
        virtual bool IsNetworkUp() const = 0;

        // Wird vom generischen ip_event_handler() fuer alle NICHT-ETH-IP-Ereignisse aufgerufen.
        virtual void OnIpEvent(int32_t event_id, void *event_data) {}

        // Periodischer Aufruf aus main.cc's Hauptschleife (WLAN: Reconnect-/AP-Fallback-
        // Zustandsmaschine voranschreiten lassen; Ethernet-only: nichts zu tun).
        virtual void Supervise() {}

        // Erlaubt der konkreten Klasse, eigene Websocket-Namespaces zu bedienen, bevor der
        // generische Plugin-Dispatch greift (webmanager::M nutzt das fuer den
        // wifimanager-Namespace). Signatur identisch zu iWebmanagerPlugin::ProvideWebsocketMessage.
        virtual eMessageReceiverResult ProvideWebsocketMessage(iWebmanagerCallback *callback, WsProtocol::Responder &reply, const uint8_t *frame, size_t frameLen)
        {
            return eMessageReceiverResult::NOT_FOR_ME;
        }

        // The answer of a Responder: through SendRawAsync() (len 0: it did not fit the buffer).
        static void send_answer(void *context, const uint8_t *data, size_t len)
        {
            auto *self = static_cast<aWebmanagerBase *>(context);
            if (len == 0)
            {
                ESP_LOGE(TAG, "answer could not be encoded (buffer too small), the client gets none");
                return;
            }
            self->answered = true;
            if (self->answer_req)
            {
                // im httpd-Task, waehrend der Frame bearbeitet wird: direkt senden
                httpd_ws_frame_t pkt = {false, false, HTTPD_WS_TYPE_BINARY, const_cast<uint8_t *>(data), len};
                esp_err_t ret = httpd_ws_send_frame(self->answer_req, &pkt);
                if (ret != ESP_OK)
                    ESP_LOGW(TAG, "answer of %u bytes could not be sent (%s)", (unsigned)len, esp_err_to_name(ret));
                return;
            }
            self->SendRawAsyncTo(self->answer_fd, data, len);
        }

        // A later answer (any task): like send_answer, but it does not touch 'answered' (the httpd task's).
        static void send_later(void *context, const uint8_t *data, size_t len)
        {
            if (len == 0)
            {
                ESP_LOGE(TAG, "answer could not be encoded (buffer too small), the client gets none");
                return;
            }
            static_cast<aWebmanagerBase *>(context)->SendRawAsync(data, len);
        }

        WsProtocol::Responder ResponderFor(const WsProtocol::FrameHeader &request, uint8_t *buffer, size_t size) override
        {
            return WsProtocol::Responder(request, buffer, size, send_later, this);
        }

        // --- Generische oeffentliche API ------------------------------------------------------

        // Rollen des Nutzers der aktuell offenen Websocket-Verbindung (0, falls keine offen ist) --
        // fuer Plugins/Message-Handler, die bestimmte Requests auf bestimmte Rollen einschraenken wollen
        // (z.B. "nur Admin/Operator duerfen schreiben"). Rollen-Bitmaske s. WsProtocol::usermanagement::Role.
        uint8_t GetCurrentSessionRoles() const { return current_ws_roles; }
        const std::string &GetCurrentSessionUsername() const { return current_ws_username; }

        bool HasRealtime()
        {
            struct timeval tv_now;
            gettimeofday(&tv_now, nullptr);
            time_t seconds_epoch = tv_now.tv_sec;
            return seconds_epoch > 1684412222; // epoch time when this code has been written
        }

        // An die zuletzt aktive Websocket-Verbindung (Benachrichtigungen, spaete Antworten). Ohne
        // Verbindung nur ein Debug-Log: Benachrichtigungen laufen auch, wenn niemand zusieht.
        esp_err_t SendRawAsync(const uint8_t* data, size_t len) override
        {
            return SendRawAsyncTo(websocket_file_descriptor, data, len, false);
        }

        // An einen bestimmten Socket; das Ziel wird beim Einreihen festgelegt. warnIfDropped: eine
        // direkte Antwort, die verloren geht, laesst den Browser bis zum Timeout warten - Warnung.
        esp_err_t SendRawAsyncTo(int fd, const uint8_t* data, size_t len, bool warnIfDropped = true)
        {
            if (!http_server)
                return ESP_FAIL;
            if (fd == -1)
            {
                if (warnIfDropped)
                    ESP_LOGW(TAG, "SendRawAsync: no websocket connection, answer of %d bytes dropped", (int)len);
                else
                    ESP_LOGD(TAG, "SendRawAsync: no active websocket connection (fd==-1), dropping %d bytes", (int)len);
                return ESP_ERR_INVALID_STATE;
            }
            auto *a = new AsyncResponse(data, len, fd);
            esp_err_t ret = httpd_queue_work(http_server, aWebmanagerBase::ws_async_send, a);
            if (ret != ESP_OK)
            {
                ESP_LOGW(TAG, "SendRawAsync: httpd_queue_work failed with %s (fd=%d), %d bytes dropped", esp_err_to_name(ret), fd, (int)len);
                // Keine Verbindung abmelden: eine volle Warteschlange heisst nicht, dass der Socket tot ist
                // (frueher fd = -1 - danach ging alles bis zum naechsten Frame des Browsers still verloren).
                // Tote Sockets meldet ws_async_send ab.
                delete (a);
            }
            return ret;
        }

        void RegisterHTTPDHandlers(httpd_handle_t httpd_handle)
        {
            httpd_uri_t files_get = {
                FILES_GLOB,
                HTTP_GET,
                [](httpd_req_t *req)
                { return static_cast<aWebmanagerBase *>(req->user_ctx)->handle_files_get(req); },
                this, false, false, nullptr};
            ESP_ERROR_CHECK(httpd_register_uri_handler(httpd_handle, &files_get));

            httpd_uri_t files_post = {
                FILES_GLOB,
                HTTP_POST,
                [](httpd_req_t *req)
                { return static_cast<aWebmanagerBase *>(req->user_ctx)->handle_files_post(req); },
                this, false, false, nullptr};
            ESP_ERROR_CHECK(httpd_register_uri_handler(httpd_handle, &files_post));

            httpd_uri_t files_delete = {
                FILES_GLOB,
                HTTP_DELETE,
                [](httpd_req_t *req)
                { return static_cast<aWebmanagerBase *>(req->user_ctx)->handle_files_delete(req); },
                this, false, false, nullptr};
            ESP_ERROR_CHECK(httpd_register_uri_handler(httpd_handle, &files_delete));

            httpd_uri_t ota_post = {
                "/ota",
                HTTP_POST,
                [](httpd_req_t *req)
                { return static_cast<aWebmanagerBase *>(req->user_ctx)->handle_ota_post(req); },
                this, false, false, nullptr};
            ESP_ERROR_CHECK(httpd_register_uri_handler(httpd_handle, &ota_post));
            
            httpd_uri_t login_post = {
                "/login",
                HTTP_POST,
                [](httpd_req_t *req)
                { return static_cast<aWebmanagerBase *>(req->user_ctx)->handle_login_post(req); },
                this, false, false, nullptr};
            ESP_ERROR_CHECK(httpd_register_uri_handler(httpd_handle, &login_post));

            httpd_uri_t logout_post = {
                "/logout",
                HTTP_POST,
                [](httpd_req_t *req)
                { return static_cast<aWebmanagerBase *>(req->user_ctx)->handle_logout_post(req); },
                this, false, false, nullptr};
            ESP_ERROR_CHECK(httpd_register_uri_handler(httpd_handle, &logout_post));

            httpd_uri_t admin_users_get = {
                "/admin/users",
                HTTP_GET,
                [](httpd_req_t *req)
                { return static_cast<aWebmanagerBase *>(req->user_ctx)->handle_admin_users_get(req); },
                this, false, false, nullptr};
            ESP_ERROR_CHECK(httpd_register_uri_handler(httpd_handle, &admin_users_get));

            httpd_uri_t admin_users_post = {
                "/admin/users",
                HTTP_POST,
                [](httpd_req_t *req)
                { return static_cast<aWebmanagerBase *>(req->user_ctx)->handle_admin_users_post(req); },
                this, false, false, nullptr};
            ESP_ERROR_CHECK(httpd_register_uri_handler(httpd_handle, &admin_users_post));

            httpd_uri_t admin_users_delete_post = {
                "/admin/users_delete",
                HTTP_POST,
                [](httpd_req_t *req)
                { return static_cast<aWebmanagerBase *>(req->user_ctx)->handle_admin_users_delete_post(req); },
                this, false, false, nullptr};
            ESP_ERROR_CHECK(httpd_register_uri_handler(httpd_handle, &admin_users_delete_post));

            httpd_uri_t account_password_post = {
                "/account/password",
                HTTP_POST,
                [](httpd_req_t *req)
                { return static_cast<aWebmanagerBase *>(req->user_ctx)->handle_account_password_post(req); },
                this, false, false, nullptr};
            ESP_ERROR_CHECK(httpd_register_uri_handler(httpd_handle, &account_password_post));

            httpd_uri_t webmanager_ws = {
                "/webmanager_ws",
                HTTP_GET,
                [](httpd_req_t *req)
                { return static_cast<webmanager::aWebmanagerBase *>(req->user_ctx)->handle_webmanager_ws(req); }, this, true, false, nullptr};
            ESP_ERROR_CHECK(httpd_register_uri_handler(httpd_handle, &webmanager_ws));
            
            if (stationPackageEnabled)
            {
                httpd_uri_t package_post = {
                    "/package", HTTP_POST,
                    [](httpd_req_t *req)
                    { return static_cast<aWebmanagerBase *>(req->user_ctx)->handle_package_post(req); },
                    this, false, false, nullptr};
                ESP_ERROR_CHECK(httpd_register_uri_handler(httpd_handle, &package_post));
            }
            httpd_uri_t webui_version_get = {
                "/webui/version", HTTP_GET,
                [](httpd_req_t *req)
                { return static_cast<aWebmanagerBase *>(req->user_ctx)->handle_webui_version_get(req); },
                this, false, false, nullptr};
            ESP_ERROR_CHECK(httpd_register_uri_handler(httpd_handle, &webui_version_get));

            httpd_uri_t webmanager_get = {
                "/*", HTTP_GET,
                [](httpd_req_t *req)
                { return static_cast<aWebmanagerBase *>(req->user_ctx)->handle_webmanager_get(req); },
                this, false, false, nullptr};
            ESP_ERROR_CHECK(httpd_register_uri_handler(httpd_handle, &webmanager_get));
            this->http_server = httpd_handle;
        }

        esp_err_t CallMeAfterInitializationToMarkCurrentPartitionAsValid()
        {
            /* Mark current app as valid */
            ESP_LOGI(TAG, "Webmanager marks current Partition as valid");
            const esp_partition_t *partition = esp_ota_get_running_partition();
            esp_ota_img_states_t ota_state;
            if (esp_ota_get_state_partition(partition, &ota_state) == ESP_OK)
            {
                if (ota_state == ESP_OTA_IMG_PENDING_VERIFY)
                {
                    esp_ota_mark_app_valid_cancel_rollback();
                }
            }
            return ESP_OK;
        }

        const char *GetHostname()
        {
            esp_netif_get_hostname(GetPrimaryNetif(), &hostname);
            return hostname;
        }

        esp_ip4_addr_t GetIpAddress()
        {
            esp_netif_ip_info_t ip = {};
            esp_netif_get_ip_info(GetPrimaryNetif(), &ip);
            return ip.ip;
        }
    };
}
#undef TAG
