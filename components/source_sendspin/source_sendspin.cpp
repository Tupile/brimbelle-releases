// source_sendspin: C++ wrapper around sendspin-cpp routing decoded PCM to the
// shared audio output. Exposes a C entry point (source_sendspin_init).
#include "source_sendspin.h"
#include "audio.h"
#include "audio_arbiter.h"
#include "board.h"
#include "net.h"
#include "config_store.h"
extern "C" {
#include "tags.h"  // C header without a C++ guard
}
#include "sendspin_store.h"

#include <atomic>
#include <cstring>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_app_desc.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "mdns.h"

#include "sendspin/client.h"
#include "sendspin/player_role.h"
#include "sendspin/metadata_role.h"
#include "sendspin/controller_role.h"

using namespace sendspin;

static const char *TAG = "source_sendspin";

#define SENDSPIN_WS_PORT 8928
#define SENDSPIN_WS_PATH "/sendspin"

// Shared state read by the UI task and a queued transport command the sendspin
// task drains (-1 means none). s_active = audio stream playing (drives the
// pause/play button); s_session = MA is engaged with this player, stays true
// across a pause (when MA ends the audio stream) and drives the screen open/close.
static std::atomic<bool> s_active{false};
static std::atomic<bool> s_session{false};
static std::atomic<int> s_pending_cmd{-1};
// Queued absolute seek (-1 none), separate from s_pending_cmd so a seek never
// stomps a queued transport command (and vice versa).
static std::atomic<int64_t> s_pending_seek{-1};
// Seek bound from the server's controller state; 0 = seek unavailable.
static std::atomic<uint32_t> s_seek_max_ms{0};
// Group volume: last value from the server (-1: not offered) and the knob
// steps not sent yet.
static std::atomic<int> s_group_vol{-1};
static std::atomic<int> s_vol_delta{0};
#define GROUP_VOL_SETTLE_US 500000  // the server state follows a command within this
static std::atomic<uint32_t> s_progress_ms{0};
static std::atomic<uint32_t> s_duration_ms{0};
static std::mutex s_meta_mutex;
static char s_title[96];
static char s_artist[96];

// Copies a text view from the library (not NUL-terminated, untrusted UTF-8)
// into a fixed buffer, without leaving half a multi-byte character at the end.
static void copy_view(char *dst, size_t size, const std::optional<std::string_view> &src)
{
    if (size == 0) {
        return;
    }
    size_t n = 0;
    if (src.has_value() && !src->empty()) {
        n = src->size() < size - 1 ? src->size() : size - 1;
        memcpy(dst, src->data(), n);
    }
    dst[n] = '\0';
    tags_utf8_trim_partial(dst);
}

namespace {

// Routes the player role's decoded PCM and stream events to the audio layer.
class BrimbellePlayerListener : public PlayerRoleListener {
public:
    PlayerRole *player = nullptr;
    std::atomic<bool> active{false};
    uint32_t sample_rate = 44100;
    uint8_t channels = 2;
    uint8_t bits = 16;

    // Stable playout clock for the sync engine. Reporting wall-clock-at-hand-off
    // jitters with DMA back-pressure and makes the sync engine insert silence /
    // skip chunks (audible stutter). Instead anchor a timestamp at the first write
    // of a stream and advance it by exactly cumulative_frames / sample_rate, which
    // tracks real playout smoothly (I2S consumes at the sample rate and audio_write
    // back-pressures to it).
    int64_t  playout_anchor_us = 0;
    uint64_t playout_frames = 0;
    bool     playout_anchored = false;

    // Fires on the sync task thread. The format describes exactly these bytes.
    size_t on_audio_output(std::span<const uint8_t> pcm, const AudioFormat &format,
                           uint32_t timeout_ms) override {
        (void)timeout_ms;
        if (!active.load() || pcm.empty()) {
            return 0;
        }
        const size_t length = pcm.size();
        if (audio_write(pcm.data(), length) != ESP_OK) {
            return 0;
        }
        // Sync feedback on a stable playout clock (see members above): anchor once
        // at the first write, then report each chunk's finish time as
        // anchor + total_frames_so_far / sample_rate.
        uint32_t frame_bytes = format.channels * (format.bits_per_sample / 8);
        if (frame_bytes && player) {
            uint32_t frames = (uint32_t)(length / frame_bytes);
            uint32_t rate = format.sample_rate ? format.sample_rate : 44100;
            if (!playout_anchored) {
                playout_anchor_us = esp_timer_get_time();
                playout_frames = 0;
                playout_anchored = true;
            }
            playout_frames += frames;
            int64_t finish = playout_anchor_us +
                             (int64_t)(playout_frames * 1000000ULL / rate);
            player->notify_audio_played(frames, finish);
        }
        return length;
    }

    // Fires on the main loop thread.
    void on_stream_start() override {
        if (!player) {
            return;
        }
        // What the server's stream/start announced; the usual format when the
        // library has nothing (it should not happen inside this callback).
        const std::optional<PlayerStreamInfo> info = player->stream_info();
        sample_rate = info && info->sample_rate ? info->sample_rate : 44100;
        channels = info && info->channels ? info->channels : 2;
        bits = info && info->bit_depth ? info->bit_depth : 16;
        if (audio_arbiter_acquire(AUDIO_SOURCE_SENDSPIN) != ESP_OK) {
            ESP_LOGW(TAG, "audio busy, cannot start sendspin stream");
            return;
        }
        if (audio_open(sample_rate, bits, channels) != ESP_OK) {
            audio_arbiter_release(AUDIO_SOURCE_SENDSPIN);
            return;
        }
        playout_anchored = false;  // re-anchor the playout clock for this stream
        active.store(true);
        s_active.store(true);   // pause/play button: stream is playing
        s_session.store(true);  // UI: engaged with MA, open the now-playing screen
        ESP_LOGI(TAG, "stream start %u Hz %u ch %u bit",
                 (unsigned)sample_rate, (unsigned)channels, (unsigned)bits);
    }

    void on_stream_end() override {
        s_active.store(false);  // UI: close the now-playing screen
        if (!active.exchange(false)) {
            return;
        }
        audio_close();
        audio_arbiter_release(AUDIO_SOURCE_SENDSPIN);
        ESP_LOGI(TAG, "stream end");
    }

    void on_volume_changed(uint8_t volume) override {
        // Since 0.7.0 the wire volume is 0..100 (values above 100 are dropped
        // at parse), same scale as audio_set_volume: pass through.
        audio_set_volume(volume > 100 ? 100 : volume);
    }
};

class BrimbelleNetworkProvider : public SendspinNetworkProvider {
public:
    bool is_network_ready() override {
        return net_state() == NET_STATE_CONNECTED;
    }
};

// Tracks whether the server offers SEEK and its bound (seek_max_ms is present
// only for seekable tracks, absent for live/unknown-duration streams). The UI
// polls source_sendspin_seek_max() to show or hide the progress knob.
class BrimbelleControllerListener : public ControllerRoleListener {
public:
    // Fires on the main loop thread.
    void on_controller_state(const ServerStateControllerObject &state) override {
        int group_vol = -1;
        for (SendspinControllerCommand c : state.supported_commands) {
            if (c == SendspinControllerCommand::VOLUME) group_vol = state.volume;
        }
        s_group_vol.store(group_vol);
        uint32_t max = 0;
        if (state.seek_max_ms.has_value()) {
            for (SendspinControllerCommand c : state.supported_commands) {
                if (c == SendspinControllerCommand::SEEK) {
                    max = *state.seek_max_ms;
                    break;
                }
            }
        }
        uint32_t prev = s_seek_max_ms.exchange(max);
        if ((prev == 0) != (max == 0)) {  // log availability edges only
            ESP_LOGI(TAG, "seek %s", max ? "available" : "unavailable");
        }
    }
    void on_controller_state_clear() override {
        s_group_vol.store(-1);
        s_vol_delta.store(0);
        s_seek_max_ms.store(0);
        s_pending_seek.store(-1);
    }
};

// Receives track metadata from the server; stores the title for the UI.
class BrimbelleMetadataListener : public MetadataRoleListener {
public:
    // The text views are valid only during the callback: copy them.
    void on_track_metadata(const TrackMetadata &m) override {
        std::lock_guard<std::mutex> lock(s_meta_mutex);
        copy_view(s_title, sizeof(s_title), m.title);
        copy_view(s_artist, sizeof(s_artist), m.artist);
        // Music Assistant empties the metadata when its queue is cleared. With
        // no stream playing there is nothing left to resume: the session is
        // over, the speaker is idle. (A pause keeps the title, so it stays.)
        if (!s_title[0] && !s_artist[0] && !s_active.load()) {
            s_session.store(false);
        }
    }
    void on_metadata_clear() override {
        // Fires on disconnect: the session is over, close the screen.
        std::lock_guard<std::mutex> lock(s_meta_mutex);
        s_title[0] = '\0';
        s_artist[0] = '\0';
        s_session.store(false);
    }
};

SendspinClient *g_client = nullptr;
BrimbellePlayerListener g_player_listener;
BrimbelleNetworkProvider g_net_provider;
SendspinNvsStore g_store;
BrimbelleMetadataListener g_metadata_listener;
BrimbelleControllerListener g_controller_listener;
MetadataRole *g_metadata = nullptr;
ControllerRole *g_controller = nullptr;
std::string g_name;
bool g_mdns_done = false;
esp_err_t advertise_mdns(const char *instance);  // defined below

void sendspin_task(void *)
{
    bool warned = false;
    int last_vol = -1;      // -1 forces one publish so the boot volume reaches the role
    bool last_ext = false;  // matches the client's default: available
    unsigned ticks = 0;
    unsigned stack_low = 0;  // lowest free stack logged so far, 0 = none yet
    int vol_target = 0;     // last group volume sent
    int64_t vol_sent_us = -GROUP_VOL_SETTLE_US;
    while (true) {
        g_client->loop();
        // Drain a UI-queued transport command on this task (sendspin-cpp is not
        // called from the UI task directly).
        int cmd = s_pending_cmd.exchange(-1);
        if (cmd >= 0 && g_controller) {
            switch ((sendspin_cmd_t)cmd) {
            case SENDSPIN_CMD_PLAY:  g_controller->send_command({.command = SendspinControllerCommand::PLAY});  break;
            case SENDSPIN_CMD_PAUSE: g_controller->send_command({.command = SendspinControllerCommand::PAUSE}); break;
            case SENDSPIN_CMD_STOP:
                g_controller->send_command({.command = SendspinControllerCommand::STOP});
                s_session.store(false);  // stop ends the session: close the screen
                break;
            case SENDSPIN_CMD_NEXT:     g_controller->send_command({.command = SendspinControllerCommand::NEXT});     break;
            case SENDSPIN_CMD_PREVIOUS: g_controller->send_command({.command = SendspinControllerCommand::PREVIOUS}); break;
            }
        }
        // Drain a UI-queued seek the same way (send_command must stay on this task).
        int64_t seek = s_pending_seek.exchange(-1);
        if (seek >= 0 && g_controller) {
            g_controller->send_command({.command = SendspinControllerCommand::SEEK,
                                        .position_ms = (uint32_t)seek});
            ESP_LOGI(TAG, "seek to %u ms sent", (unsigned)seek);
        }
        // Drain the knob's group volume steps. The server state lags a fast
        // turn, so steps sent close together build on the last target sent.
        int delta = s_vol_delta.exchange(0);
        int group_vol = s_group_vol.load();
        if (delta && g_controller && group_vol >= 0) {
            int64_t now = esp_timer_get_time();
            int base = (now - vol_sent_us < GROUP_VOL_SETTLE_US) ? vol_target : group_vol;
            vol_target = base + delta;
            if (vol_target < 0) vol_target = 0;
            if (vol_target > 100) vol_target = 100;
            vol_sent_us = now;
            g_controller->send_command({.command = SendspinControllerCommand::VOLUME,
                                        .volume = (uint8_t)vol_target});
            ESP_LOGI(TAG, "group volume %d sent", vol_target);
        }
        // Report the device volume to the server, edge-triggered, on this task
        // like every library call. Wire volume is 0..100 since 0.7.0, same
        // scale as audio_get_volume: pass through.
        int vol = audio_get_volume();
        if (vol != last_vol && g_player_listener.player) {
            last_vol = vol;
            g_player_listener.player->update_volume((uint8_t)vol);
            ESP_LOGI(TAG, "volume %d published to server", vol);
        }
        // Report the player unavailable while a non-Sendspin source owns the
        // audio output: the speaker does not yield to a stream then (see
        // on_stream_start).
        audio_source_t src = audio_arbiter_active();
        bool ext = (src != AUDIO_SOURCE_NONE && src != AUDIO_SOURCE_SENDSPIN);
        if (ext != last_ext) {
            last_ext = ext;
            g_client->set_available(!ext);
            ESP_LOGI(TAG, "client state -> %s", ext ? "unavailable (local source)" : "available");
        }
        // Snapshot interpolated playback progress for the UI.
        if (g_metadata) {
            s_progress_ms.store(g_metadata->get_track_progress_ms());
            s_duration_ms.store(g_metadata->get_track_duration_ms());
        }
        // Advertise over mDNS once the station is up (mDNS is initialized by the
        // net component on connect, not in AP provisioning mode). Keep retrying
        // until it succeeds: only mark done on ESP_OK, so a premature attempt
        // before mdns_init does not permanently skip advertising.
        if (!g_mdns_done && net_state() == NET_STATE_CONNECTED) {
            esp_err_t err = advertise_mdns(g_name.c_str());
            if (err == ESP_OK) {
                g_mdns_done = true;
                ESP_LOGI(TAG, "mDNS _sendspin._tcp advertised on port %d", SENDSPIN_WS_PORT);
            } else if (!warned) {
                ESP_LOGW(TAG, "mDNS not ready (%s), retrying", esp_err_to_name(err));
                warned = true;
            }
        }
        // Stack telemetry, about every 10 s: one line each time the lowest
        // free stack seen drops by 256 B or more (the first reading included).
        if (++ticks % 1000 == 0) {
            unsigned low = (unsigned)uxTaskGetStackHighWaterMark(nullptr);
            if (stack_low == 0 || low + 256 <= stack_low) {
                stack_low = low;
                ESP_LOGI(TAG, "sendspin task: %u B of stack never used", low);
            }
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
}

// The library does not register mDNS on ESP-IDF, so advertise the player here.
// mdns_init() is done by the net component once connected.
esp_err_t advertise_mdns(const char *instance)
{
    mdns_txt_item_t txt[] = {
        {"path", SENDSPIN_WS_PATH},
        {"name", instance},
    };
    return mdns_service_add(instance, "_sendspin", "_tcp", SENDSPIN_WS_PORT, txt, 2);
}

}  // namespace

extern "C" esp_err_t source_sendspin_init(void)
{
    // Use the configured device name (shown in Music Assistant); fall back to the
    // unique "Brimbelle <id>" when unset.
    const config_t *c = config_store_get();
    if (c && c->device_name[0]) {
        g_name = c->device_name;
    } else {
        g_name = std::string("Brimbelle ") + board_device_id();
    }

    // No client id here: since library 0.9.0 it is the public key of a key
    // pair the library generates once and keeps through g_store (NVS).
    SendspinClientConfig cfg;
    cfg.name = g_name;
    cfg.product_name = "Brimbelle";
    cfg.manufacturer = "Brimbelle";
    // Real firmware version (version.txt via PROJECT_VER): this is what Music
    // Assistant shows for the player.
    cfg.software_version = esp_app_get_description()->version;
    cfg.httpd_psram_stack = true;  // httpd task stack in PSRAM: frees internal RAM for HTTPS streaming
    // 8 KB httpd stack: 4 KB corrupted the LWIP select semaphore under load
    // (a build-time patch up to library 0.8.0, a setting since 0.10.0).
    cfg.httpd_stack_size = 8192;
    // The library's protocol task never writes flash (the store is called on
    // our sendspin task), so its stack can live in PSRAM.
    cfg.protocol_task_psram_stack = true;
    // Keep the 0.6.1 socket footprint (0.7.0 default is 4): LWIP_MAX_SOCKETS=16
    // is budgeted for config httpd + captive DNS + Sendspin WS + mDNS + the
    // stream's HTTP client, and Music Assistant needs at most 2 WS connections.
    cfg.server_max_connections = 2;
    // Couple the server port to the constant the mDNS advert uses (configurable
    // since 0.7.0, previously hardcoded to the same value inside the library).
    cfg.server_port = SENDSPIN_WS_PORT;

    g_client = new SendspinClient(std::move(cfg));

    PlayerRoleConfig pcfg;
    pcfg.audio_formats = {
        {SendspinCodecFormat::FLAC, 2, 44100, 16},
        {SendspinCodecFormat::FLAC, 2, 48000, 16},
        {SendspinCodecFormat::OPUS, 2, 48000, 16},
        {SendspinCodecFormat::PCM,  2, 44100, 16},
        {SendspinCodecFormat::PCM,  2, 48000, 16},
    };
    pcfg.audio_buffer_capacity = 1024 * 1024;  // ~6 s at 44.1k/16/2; smooths stutter (PSRAM is ample)
    pcfg.psram_stack = true;                   // sync task stack in PSRAM

    PlayerRole &player = g_client->add_player(std::move(pcfg));
    g_player_listener.player = &player;
    player.set_listener(&g_player_listener);

    // Metadata role: track title/artist/progress for the now-playing screen.
    g_metadata = &g_client->add_metadata();
    g_metadata->set_listener(&g_metadata_listener);

    // Controller role: lets the device send PLAY/PAUSE/STOP/SEEK to Music
    // Assistant; its listener tracks whether the current track is seekable.
    g_controller = &g_client->add_controller();
    g_controller->set_listener(&g_controller_listener);

    g_client->set_network_provider(&g_net_provider);
    g_client->set_persistence_provider(&g_store);
    // Guest access: a server may play without a pairing step (Music Assistant
    // approves such a device by itself). The link is encrypted, not
    // authenticated: the same trust as the unencrypted protocol had.
    g_client->set_unpaired_access_enabled(true);

    // start() runs here, on the caller's INTERNAL stack (the main task, 8 KB
    // in sdkconfig.defaults): the first boot generates the key pair and
    // writes it to NVS. The library guide asks for start() on the loop()
    // thread; the sendspin task does not exist yet, so the two never overlap.
    if (!g_client->start()) {
        ESP_LOGE(TAG, "sendspin start failed");
        return ESP_FAIL;
    }
    ESP_LOGI(TAG, "client id %s (%u B of the caller's stack never used)",
             g_client->client_id().c_str(), (unsigned)uxTaskGetStackHighWaterMark(nullptr));
    // mDNS is advertised by sendspin_task once the station connects (mDNS is not
    // initialized in AP provisioning mode).

    // 8 KB INTERNAL stack. Not PSRAM: since library 0.10.0 loop() calls the
    // store on this task (last server, output delay, pairing records), and a
    // flash write from a PSRAM stack crashes. The task logs what it never uses.
    // A failed create must fail init: without the task there is no client->loop(),
    // no command drain and no mDNS advert, which would be silent feature death.
    static TaskHandle_t s_task;
    if (xTaskCreate(sendspin_task, "sendspin", 8192, nullptr, 4, &s_task) != pdPASS) {
        ESP_LOGE(TAG, "sendspin task create failed");
        return ESP_FAIL;
    }
    ESP_LOGI(TAG, "sendspin player '%s' started", g_name.c_str());
    return ESP_OK;
}

extern "C" bool source_sendspin_active(void)
{
    return s_active.load();
}

extern "C" bool source_sendspin_session_active(void)
{
    return s_session.load();
}

extern "C" size_t source_sendspin_title(char *buf, size_t size)
{
    if (!buf || size == 0) {
        return 0;
    }
    std::lock_guard<std::mutex> lock(s_meta_mutex);
    strlcpy(buf, s_title, size);
    return strlen(buf);
}

extern "C" size_t source_sendspin_artist(char *buf, size_t size)
{
    if (!buf || size == 0) {
        return 0;
    }
    std::lock_guard<std::mutex> lock(s_meta_mutex);
    strlcpy(buf, s_artist, size);
    return strlen(buf);
}

extern "C" void source_sendspin_progress(uint32_t *pos_ms, uint32_t *dur_ms)
{
    if (pos_ms) *pos_ms = s_progress_ms.load();
    if (dur_ms) *dur_ms = s_duration_ms.load();
}

extern "C" void source_sendspin_command(sendspin_cmd_t cmd)
{
    // Mute at once on Stop: the sendspin engine keeps draining its ~6 s audio
    // buffer to the codec until the stream actually ends, so without this the
    // sound lingers for seconds after the button press.
    if (cmd == SENDSPIN_CMD_STOP) {
        audio_output_off();
    }
    s_pending_cmd.store((int)cmd);
}

extern "C" bool source_sendspin_volume_step(int delta)
{
    if (s_group_vol.load() < 0) return false;
    s_vol_delta.fetch_add(delta);
    return true;
}

extern "C" void source_sendspin_seek(uint32_t position_ms)
{
    uint32_t max = s_seek_max_ms.load();
    if (max == 0) {
        return;  // server does not offer seek right now
    }
    s_pending_seek.store(position_ms > max ? max : position_ms);
}

extern "C" uint32_t source_sendspin_seek_max(void)
{
    return s_seek_max_ms.load();
}
