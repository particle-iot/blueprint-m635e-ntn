#pragma once

#include <optional>

#include <spark_wiring_variant.h>
#include <spark_wiring_map.h>

#include "message_channel.h"

namespace particle::constrained {

class CloudProtocol;

class CloudProtocolConfig {
public:
    CloudProtocolConfig() :
            maxPayloadSize_(0) {
    }

    CloudProtocolConfig& onSend(MessageChannel::OnSend fn) {
        onSend_ = std::move(fn);
        return *this;
    }

    CloudProtocolConfig& maxPayloadSize(size_t size) {
        maxPayloadSize_ = size;
        return *this;
    }

private:
    MessageChannel::OnSend onSend_;
    size_t maxPayloadSize_;

    friend class CloudProtocol;
};

class CloudProtocol {
public:
    typedef std::function<void(int code, Variant data)> OnEvent;

    CloudProtocol() :
            state_(State::NEW) {
    }

    int init(CloudProtocolConfig conf);

    int connect();
    void disconnect();
    int receive(util::Buffer data, int port);
    int run();

    int publish(int code) {
        return publishImpl(code, std::nullopt);
    }

    int publish(int code, Variant data) {
        return publishImpl(code, std::move(data));
    }

    int subscribe(int code, OnEvent onEvent);

    // Device-initiated requests (e.g. publishes) still waiting for a cloud
    // response. Responses are only processed while the transport is up.
    size_t pendingRequests() const {
        return channel_.pendingRequests();
    }

    // Called once for every cloud-initiated request received (event,
    // diagnostics, ...), before it is handled. Not called for responses/ACKs
    // to device-initiated requests. `type` is the RequestType.
    typedef std::function<void(unsigned type)> OnRequestReceived;
    void onRequestReceived(OnRequestReceived fn) {
        onRequestReceived_ = std::move(fn);
    }

private:
    enum class State {
        NEW,
        DISCONNECTED,
        CONNECTED
    };

    MessageChannel channel_;
    CloudProtocolConfig conf_;
    Map<int, OnEvent> subscrs_;
    OnRequestReceived onRequestReceived_;
    State state_;

    int publishImpl(int code, std::optional<Variant> data);

    int receiveRequest(unsigned type, util::Buffer data, MessageChannel::OnResponse onResp);

    int receiveEventRequest(util::Buffer data, MessageChannel::OnResponse onResp);
    int receiveDiagnosticsRequest(util::Buffer data, MessageChannel::OnResponse onResp);
};

} // namespace particle::constrained
