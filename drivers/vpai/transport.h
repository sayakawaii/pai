// vpai - message transport between the virtual chip and its ONUs.
// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <map>
#include <memory>
#include <string>
#include <vector>

namespace vpai {

struct Message {
    std::string topic;
    std::string key;
    std::string value;
};

using Options = std::map<std::string, std::string>;

class Transport {
public:
    virtual ~Transport() = default;

    // Non-blocking enqueue.
    virtual void send(const std::string& topic, const std::string& key, const std::string& value) = 0;
    // Wait up to timeout_ms for inbound messages and append them to `out`.
    virtual void poll(int timeout_ms, std::vector<Message>& out) = 0;
    virtual std::string describe() const = 0;
};

// transport=kafka: the simulator topics on a Kafka/Redpanda broker (option "brokers").
std::unique_ptr<Transport> make_kafka_transport(const Options& opts, std::string& error);
// transport=loopback: in-process ONU emulator, used by unit/conformance tests.
std::unique_ptr<Transport> make_loopback_transport(const Options& opts, std::string& error);

}  // namespace vpai
