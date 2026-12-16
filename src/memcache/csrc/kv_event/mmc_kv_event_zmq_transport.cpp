/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2025-2025. All rights reserved.
 * MemCache_Hybrid is licensed under Mulan PSL v2.
 * You can use this software according to the terms and conditions of the Mulan PSL v2.
 * You may obtain a copy of Mulan PSL v2 at:
 *          http://license.coscl.org.cn/MulanPSL2
 * THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
 * EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
 * MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
 * See the Mulan PSL v2 for more details.
*/
#include "mmc_kv_event_zmq_transport.h"

#include <arpa/inet.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <zmq.h>

#include <cerrno>
#include <cstring>
#include <string_view>
#include <utility>

#include "mmc_kv_event.h"
#include "mmc_logger.h"

namespace ock {
namespace mmc {
namespace kv_event {
namespace {

constexpr int K_ZMQ_SEND_HWM = 10000;
constexpr int K_ZMQ_LINGER_MS = 0;
constexpr int K_ZMQ_IPV6_ENABLED = 1;
constexpr size_t K_CURVE_KEY_BIN_SIZE = 32;
constexpr size_t K_CURVE_KEY_Z85_LEN = 40;

/**
 * @brief Use the first matching local interface with a valid index to supply the IPv6 scope for libzmq.
 * @param endpoint [in/out] Bracketed link-local IPv6 endpoint without a scope. On success, the interface
 *                          index is inserted before the closing bracket, e.g. tcp://[fe80::1%5]:5557.
 * @param target   [in] Binary IPv6 address from the endpoint to match against local interface addresses.
 * @return true if the scope was added, false if interface enumeration failed or no usable match was found.
 */
bool AddLinkLocalScope(std::string &endpoint, const in6_addr &target)
{
    const auto end = endpoint.rfind(']');
    ifaddrs *interfaces = nullptr;
    if (getifaddrs(&interfaces) != 0) {
        const int error = errno;
        MMC_LOG_ERROR("kv_events: cannot list local interfaces for "
                      << endpoint << ": " << std::strerror(error)
                      << ". Specify the interface in ock.mmc.kv_events.endpoint, e.g. " << endpoint.substr(0, end)
                      << "%eth0" << endpoint.substr(end) << " for eth0.");
        return false;
    }
    const std::unique_ptr<ifaddrs, decltype(&freeifaddrs)> guard(interfaces, freeifaddrs);
    for (auto *ifa = interfaces; ifa != nullptr; ifa = ifa->ifa_next) {
        if (ifa->ifa_addr == nullptr || ifa->ifa_addr->sa_family != AF_INET6) {
            continue;
        }
        const auto *local = reinterpret_cast<const sockaddr_in6 *>(ifa->ifa_addr);
        if (!IN6_ARE_ADDR_EQUAL(&local->sin6_addr, &target)) {
            continue;
        }
        const auto index = if_nametoindex(ifa->ifa_name);
        if (index != 0) {
            endpoint.insert(end, "%" + std::to_string(index));
            return true;
        }
    }
    MMC_LOG_ERROR("kv_events: no usable local interface for "
                  << endpoint
                  << ". Check /proc/net/if_inet6 and set ock.mmc.kv_events.endpoint to a local IPv6 address.");
    return false;
}

/**
 * @brief Check that the TCP host is an IPv4 address or a bracketed IPv6 address before calling zmq_bind.
 * @param endpoint [in/out] Bind endpoint. Only link-local IPv6 addresses without an explicit scope are
 *                          updated. Non-TCP endpoints pass through unchanged.
 * @return true to proceed with binding, false if the host is invalid or the scope cannot be resolved.
 */
bool PrepareBindEndpoint(std::string &endpoint)
{
    constexpr std::string_view prefix = "tcp://";
    if (endpoint.compare(0, prefix.size(), prefix) != 0) {
        return true;
    }
    const auto hostPort = endpoint.substr(prefix.size());
    const auto host = hostPort.substr(0, hostPort.rfind(':'));
    in_addr ipv4{};
    if (inet_pton(AF_INET, host.c_str(), &ipv4) == 1) {
        return true;
    }
    if (host.empty() || host.front() != '[' || host.back() != ']') {
        MMC_LOG_ERROR("kv_events disabled: invalid ock.mmc.kv_events.endpoint "
                      << endpoint
                      << ". Use an IPv4 address or enclose IPv6 in square brackets, e.g. "
                         "tcp://0.0.0.0:5557 or tcp://[fe80::1]:5557. Meta Service will continue starting.");
        return false;
    }

    constexpr size_t bracketCount = 2;
    const auto address = host.substr(1, host.size() - bracketCount);
    const auto zone = address.find('%');
    in6_addr ipv6{};
    if (inet_pton(AF_INET6, address.substr(0, zone).c_str(), &ipv6) != 1) {
        MMC_LOG_ERROR("kv_events disabled: invalid IPv6 address in ock.mmc.kv_events.endpoint "
                      << endpoint << ". Use a local IPv6 address, e.g. tcp://[fe80::1]:5557.");
        return false;
    }
    if (zone != std::string::npos || !IN6_IS_ADDR_LINKLOCAL(&ipv6)) {
        return true;
    }
    return AddLinkLocalScope(endpoint, ipv6);
}

bool ValidateCurveServerKeys(const KvEventConfig &config)
{
    if (config.curveServerPublicKey.empty() || config.curveServerSecretKey.empty()) {
        MMC_LOG_ERROR("kv_events: curve_enable=true but server key is missing, FALLBACK TO PLAINTEXT");
        return false;
    }
    if (config.curveServerPublicKey.size() != K_CURVE_KEY_Z85_LEN ||
        config.curveServerSecretKey.size() != K_CURVE_KEY_Z85_LEN) {
        MMC_LOG_ERROR("kv_events: curve key length must be " << K_CURVE_KEY_Z85_LEN
                                                             << " Z85 chars, FALLBACK TO PLAINTEXT");
        return false;
    }
    uint8_t dummy[K_CURVE_KEY_BIN_SIZE] = {0};
    if (zmq_z85_decode(dummy, config.curveServerPublicKey.c_str()) == nullptr ||
        zmq_z85_decode(dummy, config.curveServerSecretKey.c_str()) == nullptr) {
        MMC_LOG_ERROR("kv_events: invalid CURVE key, FALLBACK TO PLAINTEXT");
        return false;
    }
    return true;
}

void ApplyCurveServer(void *socket, const KvEventConfig &config)
{
    if (!config.curveEnable || !ValidateCurveServerKeys(config)) {
        return;
    }
    int on = 1;
    // ZMQ_CURVE_PUBLICKEY/SECRETKEY expect the 40-char Z85 string (41 bytes incl. NUL),
    // NOT the decoded 32-byte binary. Length < 41 yields EINVAL.
    // Set ZMQ_CURVE_SERVER LAST: if any key option fails, the socket must stay in
    // plaintext mode, otherwise a half-configured CURVE server would break zmq_bind
    // while the log claims a plaintext fallback.
    const size_t curveKeyOptLen = K_CURVE_KEY_Z85_LEN + 1;
    if (zmq_setsockopt(socket, ZMQ_CURVE_PUBLICKEY, config.curveServerPublicKey.c_str(), curveKeyOptLen) != 0) {
        MMC_LOG_ERROR("kv_events: failed to set ZMQ_CURVE_PUBLICKEY: " << zmq_strerror(zmq_errno())
                                                                       << ", FALLBACK TO PLAINTEXT");
        return;
    }
    if (zmq_setsockopt(socket, ZMQ_CURVE_SECRETKEY, config.curveServerSecretKey.c_str(), curveKeyOptLen) != 0) {
        MMC_LOG_ERROR("kv_events: failed to set ZMQ_CURVE_SECRETKEY: " << zmq_strerror(zmq_errno())
                                                                       << ", FALLBACK TO PLAINTEXT");
        return;
    }
    if (zmq_setsockopt(socket, ZMQ_CURVE_SERVER, &on, sizeof(on)) != 0) {
        MMC_LOG_ERROR("kv_events: failed to set ZMQ_CURVE_SERVER: " << zmq_strerror(zmq_errno())
                                                                    << ", FALLBACK TO PLAINTEXT");
        return;
    }
    MMC_LOG_TRACE("kv_events: ZMQ CURVE encryption enabled (server-only auth)");
}

class ZmqMsg {
public:
    ZmqMsg()
    {
        zmq_msg_init(&msg_);
    }
    explicit ZmqMsg(size_t size)
    {
        zmq_msg_init_size(&msg_, size);
    }
    ~ZmqMsg()
    {
        zmq_msg_close(&msg_);
    }

    ZmqMsg(const ZmqMsg &) = delete;
    ZmqMsg &operator=(const ZmqMsg &) = delete;

    zmq_msg_t *Get()
    {
        return &msg_;
    }
    void *Data()
    {
        return zmq_msg_data(&msg_);
    }

private:
    zmq_msg_t msg_{};
};

class ZmqPubTransport : public IKvEventTransport {
public:
    ZmqPubTransport(void *context, void *socket, std::string topic)
        : context_(context), socket_(socket), topic_(std::move(topic))
    {}

    ~ZmqPubTransport() override
    {
        if (socket_ != nullptr) {
            zmq_close(socket_);
            socket_ = nullptr;
        }
        if (context_ != nullptr) {
            zmq_ctx_destroy(context_);
            context_ = nullptr;
        }
    }

    ZmqPubTransport(const ZmqPubTransport &) = delete;
    ZmqPubTransport &operator=(const ZmqPubTransport &) = delete;

    bool Send(uint64_t seq, const std::string &payload) override
    {
        MMC_LOG_DEBUG("kv_events: prepare to send payload[:10]=" << payload.substr(0, 10) << " seq=" << seq);
        const auto seqBe = EncodeBigEndianU64(seq);

        ZmqMsg topicMsg(topic_.size());
        ZmqMsg seqMsg(seqBe.size());
        ZmqMsg payloadMsg(payload.size());
        std::memcpy(topicMsg.Data(), topic_.data(), topic_.size());
        std::memcpy(seqMsg.Data(), seqBe.data(), seqBe.size());
        std::memcpy(payloadMsg.Data(), payload.data(), payload.size());

        if (zmq_msg_send(topicMsg.Get(), socket_, ZMQ_SNDMORE | ZMQ_DONTWAIT) < 0) {
            MMC_LOG_WARN("kv_events: send topic frame failed: " << zmq_strerror(zmq_errno()));
            return false;
        }
        if (zmq_msg_send(seqMsg.Get(), socket_, ZMQ_SNDMORE | ZMQ_DONTWAIT) < 0) {
            MMC_LOG_WARN("kv_events: send seq frame failed: " << zmq_strerror(zmq_errno()));
            return false;
        }
        if (zmq_msg_send(payloadMsg.Get(), socket_, ZMQ_DONTWAIT) < 0) {
            MMC_LOG_WARN("kv_events: send payload frame failed: " << zmq_strerror(zmq_errno()));
            return false;
        }
        return true;
    }

private:
    void *context_{nullptr};
    void *socket_{nullptr};
    std::string topic_;
};

} // namespace

std::unique_ptr<IKvEventTransport> MakeZmqPubTransport(const KvEventConfig &config)
{
    if (!config.enabled) {
        return nullptr;
    }
    if (config.bindEndpoint.empty()) {
        MMC_LOG_ERROR("kv_events enabled but bind_endpoint is empty, publisher disabled");
        return nullptr;
    }
    if (config.topic.empty()) {
        MMC_LOG_ERROR("kv_events enabled but topic is empty, publisher disabled");
        return nullptr;
    }

    auto endpoint = config.bindEndpoint;
    if (!PrepareBindEndpoint(endpoint)) {
        return nullptr;
    }

    void *context = zmq_ctx_new();
    if (context == nullptr) {
        MMC_LOG_ERROR("kv_events: failed to create ZMQ context");
        return nullptr;
    }
    void *socket = zmq_socket(context, ZMQ_PUB);
    if (socket == nullptr) {
        MMC_LOG_ERROR("kv_events: failed to create ZMQ PUB socket: " << zmq_strerror(zmq_errno()));
        zmq_ctx_destroy(context);
        return nullptr;
    }

    int hwm = K_ZMQ_SEND_HWM;
    (void)zmq_setsockopt(socket, ZMQ_SNDHWM, &hwm, sizeof(hwm));
    int linger = K_ZMQ_LINGER_MS;
    (void)zmq_setsockopt(socket, ZMQ_LINGER, &linger, sizeof(linger));
    // Enable dual-stack support before bind for both IPv4 and IPv6 endpoints.
    int ipv6 = K_ZMQ_IPV6_ENABLED;
    (void)zmq_setsockopt(socket, ZMQ_IPV6, &ipv6, sizeof(ipv6));

    ApplyCurveServer(socket, config);

    if (zmq_bind(socket, endpoint.c_str()) != 0) {
        MMC_LOG_ERROR("kv_events: zmq_bind failed for " << endpoint << ": " << zmq_strerror(zmq_errno()));
        zmq_close(socket);
        zmq_ctx_destroy(context);
        return nullptr;
    }

    MMC_LOG_TRACE("kv_events publisher bound on " << endpoint << " topic=" << config.topic << " model_name="
                                                  << config.modelName << " tenant_id=" << config.tenantId);
    return std::make_unique<ZmqPubTransport>(context, socket, config.topic);
}

} // namespace kv_event
} // namespace mmc
} // namespace ock
