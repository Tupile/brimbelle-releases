#include "sendspin_store.h"

#include <cstring>

#include "esp_log.h"
#include "nvs.h"

static const char *TAG = "sendspin_store";
static const char *NS = "sendspin";

// The library's keys are 12 characters at most (persistence_keys.h); NVS
// allows 15. A longer key is refused, never cut: a cut key could collide.
static bool key_copy(std::string_view key, char out[NVS_KEY_NAME_MAX_SIZE])
{
    if (key.empty() || key.size() >= NVS_KEY_NAME_MAX_SIZE) {
        ESP_LOGE(TAG, "key of %u characters refused", (unsigned)key.size());
        return false;
    }
    memcpy(out, key.data(), key.size());
    out[key.size()] = '\0';
    return true;
}

std::optional<size_t> SendspinNvsStore::read_blob(std::string_view key, std::span<uint8_t> out)
{
    char k[NVS_KEY_NAME_MAX_SIZE];
    // An empty buffer would make NVS answer the stored length, not data.
    if (out.empty() || !key_copy(key, k)) {
        return std::nullopt;
    }
    nvs_handle_t h;
    esp_err_t err = nvs_open(NS, NVS_READONLY, &h);
    if (err != ESP_OK) {
        // No namespace yet is the normal first boot, not an error.
        if (err != ESP_ERR_NVS_NOT_FOUND) {
            ESP_LOGE(TAG, "open for read failed: %s", esp_err_to_name(err));
        }
        return std::nullopt;
    }
    size_t len = out.size();
    err = nvs_get_blob(h, k, out.data(), &len);
    nvs_close(h);
    if (err == ESP_OK) {
        return len;
    }
    // Absent, or larger than the caller's buffer: both read as "nothing".
    if (err != ESP_ERR_NVS_NOT_FOUND) {
        ESP_LOGE(TAG, "read of '%s' failed: %s", k, esp_err_to_name(err));
    }
    return std::nullopt;
}

bool SendspinNvsStore::write_blob(std::string_view key, std::span<const uint8_t> data)
{
    char k[NVS_KEY_NAME_MAX_SIZE];
    if (!key_copy(key, k)) {
        return false;
    }
    nvs_handle_t h;
    esp_err_t err = nvs_open(NS, NVS_READWRITE, &h);
    if (err == ESP_OK) {
        err = nvs_set_blob(h, k, data.data(), data.size());
        if (err == ESP_OK) {
            err = nvs_commit(h);
        }
        nvs_close(h);
    }
    if (err != ESP_OK) {
        // The library keeps the value in RAM for this boot and reports what
        // the next boot loses. A key pair that cannot be stored means a new
        // identity, so a new player on the server, at every boot.
        ESP_LOGE(TAG, "write of '%s' (%u B) failed: %s", k, (unsigned)data.size(), esp_err_to_name(err));
        return false;
    }
    return true;
}
