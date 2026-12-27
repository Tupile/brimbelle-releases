// sendspin_store: keeps the sendspin-cpp library's small state blobs (the
// identity key pair, pairing records, last server, output delay) in NVS.
// The library owns the content; this is a plain byte store.
//
// Every method writes or reads flash: the library calls them from start(),
// stop() and the task that runs client->loop(). All must run on an INTERNAL
// stack (a flash write from a PSRAM stack crashes).
#pragma once

#include "sendspin/client.h"

class SendspinNvsStore : public sendspin::SendspinPersistenceProvider {
public:
    std::optional<size_t> read_blob(std::string_view key, std::span<uint8_t> out) override;
    bool write_blob(std::string_view key, std::span<const uint8_t> data) override;
};
