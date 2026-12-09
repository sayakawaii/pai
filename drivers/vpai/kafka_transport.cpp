// SPDX-License-Identifier: Apache-2.0
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <iterator>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include <librdkafka/rdkafkacpp.h>

#include "codec.h"
#include "transport.h"

namespace vpai {
namespace {

std::string opt(const Options& o, const std::string& k, const std::string& dflt) {
    auto it = o.find(k);
    return it == o.end() ? dflt : it->second;
}

class KafkaTransport final : public Transport {
public:
    bool init(const Options& opts, std::string& error) {
        brokers_ = opt(opts, "brokers", "localhost:9092");
        const int wait_s = std::stoi(opt(opts, "topic_wait_s", "30"));

        std::unique_ptr<RdKafka::Conf> pc(RdKafka::Conf::create(RdKafka::Conf::CONF_GLOBAL));
        if (pc->set("bootstrap.servers", brokers_, error) != RdKafka::Conf::CONF_OK) return false;
        pc->set("linger.ms", "2", error);
        pc->set("queue.buffering.max.messages", "1000000", error);
        producer_.reset(RdKafka::Producer::create(pc.get(), error));
        if (!producer_) return false;

        std::unique_ptr<RdKafka::Conf> cc(RdKafka::Conf::create(RdKafka::Conf::CONF_GLOBAL));
        cc->set("bootstrap.servers", brokers_, error);
        cc->set("group.id", "vpai-" + opt(opts, "olt_id", "olt-1") + "-" + std::to_string(getpid()), error);
        cc->set("enable.auto.commit", "false", error);
        cc->set("enable.partition.eof", "false", error);
        consumer_.reset(RdKafka::KafkaConsumer::create(cc.get(), error));
        if (!consumer_) return false;

        // Assign every partition at the log end instead of joining a group:
        // no rebalance delay and no replay of stale history.
        // consume_topics (comma separated) is for the ONU side.
        std::vector<std::string> topics{topic::kPloamUs, topic::kOmciUs, topic::kDbaSr, topic::kCommands};
        const std::string custom = opt(opts, "consume_topics", "");
        if (!custom.empty()) {
            topics.clear();
            for (std::size_t pos = 0; pos <= custom.size();) {
                const auto end = std::min(custom.find(',', pos), custom.size());
                if (end > pos) topics.push_back(custom.substr(pos, end - pos));
                pos = end + 1;
            }
        }
        std::vector<RdKafka::TopicPartition*> parts;
        for (const auto& t : topics) {
            int count = 0;
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(wait_s);
            while (count == 0) {
                count = partition_count(t);
                if (count > 0) break;
                if (std::chrono::steady_clock::now() > deadline) {
                    error = "topic " + t + " not found on " + brokers_;
                    return false;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(500));
            }
            for (int p = 0; p < count; ++p) parts.push_back(RdKafka::TopicPartition::create(t, p, log_end(t, p)));
        }
        // Created together with the topics above by simulators that have a
        // packet path; without it traps never fire.
        const int packet_parts = custom.empty() ? partition_count(topic::kPacketUs) : -1;
        if (packet_parts > 0) {
            for (int p = 0; p < packet_parts; ++p)
                parts.push_back(RdKafka::TopicPartition::create(topic::kPacketUs, p, log_end(topic::kPacketUs, p)));
            // Downstream frames are rare; without cached metadata the first
            // one waits about a second for a lookup.
            partition_count(topic::kPacketDs);
        } else if (packet_parts == 0) {
            std::fprintf(stderr, "vpai: no topic %s on %s, packet path disabled\n", topic::kPacketUs.c_str(),
                         brokers_.c_str());
        }
        // The first message to a topic without cached metadata waits for a
        // lookup: after a warm restart that outlasts the keepalive LOS window.
        if (custom.empty())
            for (const auto* t : {&topic::kPloamDs, &topic::kOmciDs, &topic::kDbaGrants}) partition_count(*t);
        const auto rc = consumer_->assign(parts);
        RdKafka::TopicPartition::destroy(parts);
        if (rc != RdKafka::ERR_NO_ERROR) {
            error = "assign failed: " + RdKafka::err2str(rc);
            return false;
        }
        if (std::find(topics.begin(), topics.end(), topic::kCommands) != topics.end()) wait_fetching();
        return true;
    }

    ~KafkaTransport() override {
        if (consumer_) consumer_->close();
        if (producer_) producer_->flush(2000);
    }

    void send(const std::string& t, const std::string& key, const std::string& value) override {
        for (int attempt = 0; attempt < 50; ++attempt) {
            const auto rc = producer_->produce(t, RdKafka::Topic::PARTITION_UA, RdKafka::Producer::RK_MSG_COPY,
                                               const_cast<char*>(value.data()), value.size(), key.data(),
                                               key.size(), 0, nullptr);
            if (rc != RdKafka::ERR__QUEUE_FULL) return;
            producer_->poll(10);
        }
    }

    void poll(int timeout_ms, std::vector<Message>& out) override {
        producer_->poll(0);
        int wait = timeout_ms;
        if (!early_.empty()) {
            std::move(early_.begin(), early_.end(), std::back_inserter(out));
            early_.clear();
            wait = 0;
        }
        for (int i = 0; i < 4096; ++i) {
            std::unique_ptr<RdKafka::Message> m(consumer_->consume(wait));
            wait = 0;
            if (!m || m->err() == RdKafka::ERR__TIMED_OUT) break;
            if (m->err() != RdKafka::ERR_NO_ERROR) continue;
            out.push_back(to_message(*m));
        }
    }

    std::string describe() const override { return "kafka://" + brokers_; }

private:
    static Message to_message(const RdKafka::Message& m) {
        Message msg;
        msg.topic = m.topic_name();
        if (m.key()) msg.key = *m.key();
        msg.value.assign(static_cast<const char*>(m.payload()), m.len());
        return msg;
    }

    // Returns once the consumer fetches: it sends itself a marker on the
    // commands topic and waits for it. A fresh consumer takes a while to
    // connect and fetch, and a request sent before then (a warm restart's
    // first keepalive) can have its reply arrive late enough to look like
    // LOS. The marker names no OLT, so every reader of the topic drops it;
    // what arrives meanwhile goes to the first poll.
    void wait_fetching() {
        const std::string marker =
            R"({"olt":"vpai-ready/)" + std::to_string(getpid()) + "/" +
            std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + R"("})";
        send(topic::kCommands, "", marker);
        producer_->flush(2000);
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (std::chrono::steady_clock::now() < deadline) {
            std::unique_ptr<RdKafka::Message> m(consumer_->consume(100));
            if (!m || m->err() != RdKafka::ERR_NO_ERROR) continue;
            auto msg = to_message(*m);
            if (msg.topic == topic::kCommands && msg.value == marker) return;
            early_.push_back(std::move(msg));
        }
        std::fprintf(stderr, "vpai: %s: consumer not fetching after 10 s\n", brokers_.c_str());
    }

    // The log end now. OFFSET_END would be resolved at the first fetch, which
    // can skip replies to requests sent right after start (a warm restart's
    // first keepalive).
    std::int64_t log_end(const std::string& t, int partition) {
        std::int64_t low = 0, high = 0;
        if (consumer_->query_watermark_offsets(t, partition, &low, &high, 5000) == RdKafka::ERR_NO_ERROR) return high;
        return RdKafka::Topic::OFFSET_END;
    }

    int partition_count(const std::string& t) {
        std::unique_ptr<RdKafka::Topic> topic(RdKafka::Topic::create(producer_.get(), t, nullptr, err_));
        RdKafka::Metadata* md = nullptr;
        if (producer_->metadata(false, topic.get(), &md, 5000) != RdKafka::ERR_NO_ERROR || !md) return 0;
        int count = 0;
        for (const auto* tm : *md->topics())
            if (tm->topic() == t && tm->err() == RdKafka::ERR_NO_ERROR)
                count = static_cast<int>(tm->partitions()->size());
        delete md;
        return count;
    }

    std::string brokers_;
    std::string err_;
    std::unique_ptr<RdKafka::Producer> producer_;
    std::unique_ptr<RdKafka::KafkaConsumer> consumer_;
    std::vector<Message> early_;  // consumed while waiting in wait_fetching
};

}  // namespace

std::unique_ptr<Transport> make_kafka_transport(const Options& opts, std::string& error) {
    auto t = std::make_unique<KafkaTransport>();
    if (!t->init(opts, error)) return nullptr;
    return t;
}

}  // namespace vpai
