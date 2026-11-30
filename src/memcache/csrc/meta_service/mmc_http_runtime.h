/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
 * MemCache_Hybrid is licensed under Mulan PSL v2.
 * You can use this software according to the terms and conditions of the Mulan PSL v2.
 * You may obtain a copy of Mulan PSL v2 at:
 *          http://license.coscl.org.cn/MulanPSL2
 * THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
 * EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
 * MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
 * See the Mulan PSL v2 for more details.
*/
#ifndef MEMCACHE_MMC_HTTP_RUNTIME_H
#define MEMCACHE_MMC_HTTP_RUNTIME_H
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>
#include "mmc_acc_runtime.h"
namespace ock::mmc_acc {
enum class AccHttpMethod : uint8_t { GET, HEAD, POST, PUT, DELETE, CONNECT, OPTIONS, TRACE, PATCH };
// HTTP status codes used by the REST server; values follow RFC 9110.
enum class AccHttpStatusCode : uint16_t {
    OK = 200,                     /* 200 OK */
    CREATED = 201,                /* 201 Created */
    ACCEPTED = 202,               /* 202 Accepted */
    NO_CONTENT = 204,             /* 204 No Content */
    MOVED_PERMANENTLY = 301,      /* 301 Moved Permanently */
    FOUND = 302,                  /* 302 Found */
    NOT_MODIFIED = 304,           /* 304 Not Modified */
    BAD_REQUEST = 400,            /* 400 Bad Request */
    UNAUTHORIZED = 401,           /* 401 Unauthorized */
    FORBIDDEN = 403,              /* 403 Forbidden */
    NOT_FOUND = 404,              /* 404 Not Found */
    METHOD_NOT_ALLOWED = 405,     /* 405 Method Not Allowed */
    REQUEST_TIMEOUT = 408,        /* 408 Request Timeout */
    CONFLICT = 409,               /* 409 Conflict */
    GONE = 410,                   /* 410 Gone */
    LENGTH_REQUIRED = 411,        /* 411 Length Required */
    PAYLOAD_TOO_LARGE = 413,      /* 413 Payload Too Large */
    UNSUPPORTED_MEDIA_TYPE = 415, /* 415 Unsupported Media Type */
    TOO_MANY_REQUESTS = 429,      /* 429 Too Many Requests */
    INTERNAL_SERVER_ERROR = 500,  /* 500 Internal Server Error */
    NOT_IMPLEMENTED = 501,        /* 501 Not Implemented */
    SERVICE_UNAVAILABLE = 503,    /* 503 Service Unavailable */
};
class AccHttpRequestContext {
public:
    explicit AccHttpRequestContext(smem_acc_http_request_t request);
    const void *BodyPtr() const;
    uint32_t BodyLen() const;
    bool Param(const std::string &name, std::string &value) const;
    std::multimap<std::string, std::string> Params() const;
    int32_t Reply(AccHttpStatusCode status, const std::string &contentType, const std::string &body);

private:
    smem_acc_http_request_t request_;
};
using AccHttpReqHandler = std::function<int32_t(AccHttpRequestContext &)>;
struct AccHttpServerOptions {
    std::string listenIp;
    uint16_t listenPort{9966};
    uint16_t workerCount{2};
    bool enableListener{true};
    size_t maxBodySize{10 * 1024 * 1024};
};
class AccHttpServer : public mmc::MmcReferable {
public:
    static mmc::MmcRef<AccHttpServer> Create();
    AccHttpServer();
    ~AccHttpServer() override;
    void RegisterHttpHandler(AccHttpMethod method, const std::string &path, const AccHttpReqHandler &handler);
    void RegisterLinkBrokenHandler(const AccLinkBrokenHandler &handler);
    void RegisterDecryptHandler(const AccDecryptHandler &handler);
    int32_t LoadDynamicLib(const std::string &path);
    int32_t Start(const AccHttpServerOptions &options, const AccTlsOption &tls);
    void Stop();

private:
    struct Route {
        AccHttpReqHandler handler;
    };
    static int32_t OnRequest(void *, smem_acc_http_request_t);
    static int32_t OnBroken(void *, smem_acc_link_t);
    static int32_t OnDecrypt(void *, const char *, size_t, uint8_t *, size_t);
    smem_acc_server_t handle_{nullptr};
    std::vector<std::unique_ptr<Route>> routes_;
    AccLinkBrokenHandler broken_;
    AccDecryptHandler decrypt_;
};
using AccHttpServerPtr = mmc::MmcRef<AccHttpServer>;
} // namespace ock::mmc_acc
#endif
