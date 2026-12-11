#pragma once

#include <chrono>
#include <cstddef>
#include <memory>
#include <string>
#include <vector>

namespace hmi::server
{
class InferenceSession;

struct HttpOptions
{
    std::string host = "127.0.0.1";
    int port = 8080;
    std::string bearer_token;
    std::string allowed_origin;
    std::size_t workers = 2;
    std::size_t queued_connections = 4;
    std::size_t inference_queue = 4;
    std::chrono::milliseconds inference_wait{30000};
};

class HttpServer
{
public:
    HttpServer(InferenceSession &session, HttpOptions options);
    // Sessions have distinct model state and outlive the server.
    HttpServer(std::vector<InferenceSession *> sessions, HttpOptions options);
    ~HttpServer();
    HttpServer(const HttpServer &) = delete;
    HttpServer &operator=(const HttpServer &) = delete;

    bool bind(std::string *error = nullptr);
    // Blocks until the listener stops and accepted requests finish.
    bool listen();
    void stop();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
}
