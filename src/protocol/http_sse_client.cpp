#include "protocol/protocol.hpp"
#include <curl/curl.h>
#include <memory>

namespace kilncode {
namespace {
std::string endpoint(const TransportOptions& config) {
    std::string url = config.base_url;
    while (url.ends_with('/'))
        url.pop_back();
    auto split = url.find("://");
    if (split == url.npos || url.find_first_of("?#@\r\n\t ") != url.npos)
        throw Error("invalid KILNCODE_BASE_URL");
    auto authority = url.substr(split + 3, url.find('/', split + 3) - (split + 3));
    auto host = authority.substr(0, authority.rfind(':'));
    bool loopback =
        host == "127.0.0.1" || host == "localhost" || host == "[::1]" || authority == "[::1]";
    if (authority.empty() ||
        (!url.starts_with("https://") && !(url.starts_with("http://") && loopback)))
        throw Error("KILNCODE_BASE_URL must use HTTPS (except localhost)");
    if (!url.ends_with("/v1")) url += "/v1";
    return url + (config.protocol == ProtocolKind::OpenAIResponses ? "/responses" : "/messages");
}

struct Stream {
    CURL* curl;
    std::function<void(const Json&)> receive;
    std::exception_ptr failure;
    std::string buffer;
    std::string data;
    size_t total = 0;
    bool plain = false;

    void dispatch() {
        if (!data.empty() && data != "[DONE]") receive(Json::parse(data));
        data.clear();
    }

    void feed(std::string_view chunk) {
        total += chunk.size();
        if (total > 16 * 1024 * 1024) throw Error("API response exceeds 16 MiB");
        buffer.append(chunk);
        long status = 0;
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
        if (status < 200 || status >= 300 || plain) return;
        auto first = buffer.find_first_not_of("\r\n\t ");
        if (first != buffer.npos && buffer[first] == '{') {
            plain = true;
            return;
        }
        size_t start = 0;
        for (;;) {
            auto end = buffer.find('\n', start);
            if (end == buffer.npos) break;
            std::string_view line(buffer.data() + start, end - start);
            if (line.ends_with('\r')) line.remove_suffix(1);
            if (line.empty()) {
                dispatch();
            } else if (line.starts_with("data:")) {
                line.remove_prefix(5);
                if (line.starts_with(' ')) line.remove_prefix(1);
                if (!data.empty()) data.push_back('\n');
                data += line;
            }
            start = end + 1;
        }
        buffer.erase(0, start);
    }

    static size_t write(char* ptr, size_t size, size_t count, void* userdata) noexcept {
        auto& self = *static_cast<Stream*>(userdata);
        try {
            self.feed({ptr, size * count});
            return size * count;
        } catch (...) {
            self.failure = std::current_exception();
            return 0;
        }
    }
};

int progress(void*, curl_off_t, curl_off_t, curl_off_t, curl_off_t) {
    return interrupted ? 1 : 0;
}

struct Headers {
    curl_slist* head = nullptr;
    ~Headers() { curl_slist_free_all(head); }
    void add(const std::string& line) {
        auto* next = curl_slist_append(head, line.c_str());
        if (!next) throw std::bad_alloc();
        head = next;
    }
};
}

void post(const TransportOptions& config, const Json& body,
          const std::function<void(const Json&)>& receive) {
    auto url = endpoint(config);
    if ((!config.anonymous && config.api_key.empty()) ||
        config.api_key.find_first_of(" \t\r\n") != std::string::npos)
        throw Error("请设置有效的 KILNCODE_API_KEY");
    Headers headers;
    headers.add("Content-Type: application/json");
    headers.add("Accept: text/event-stream, application/json");
    if (config.protocol == ProtocolKind::OpenAIResponses) {
        if (!config.anonymous) headers.add("Authorization: Bearer " + config.api_key);
    } else {
        if (!config.anonymous) headers.add("x-api-key: " + config.api_key);
        headers.add("anthropic-version: 2023-06-01");
    }
    std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> handle(curl_easy_init(), curl_easy_cleanup);
    auto* curl = handle.get();
    if (!curl) throw Error("curl initialization failed");
    auto payload = dump(body);
    Stream stream{curl, receive, {}, {}, {}};
    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "kilncode/" KILNCODE_VERSION);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, payload.c_str());
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers.head);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 15L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 180L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, Stream::write);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &stream);
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, progress);
    // Service the local control socket even when the provider is silent.
    std::unique_ptr<CURLM, decltype(&curl_multi_cleanup)> multi(curl_multi_init(),
                                                                curl_multi_cleanup);
    if (!multi || curl_multi_add_handle(multi.get(), curl) != CURLM_OK)
        throw Error("curl multi initialization failed");
    struct Detach {
        CURLM* multi;
        CURL* easy;
        ~Detach() { curl_multi_remove_handle(multi, easy); }
    } detach{multi.get(), curl};
    int running = 1;
    while (running && !interrupted) {
        if (config.pump) config.pump();
        if (curl_multi_perform(multi.get(), &running) != CURLM_OK)
            throw TransportError("curl multi transfer failed");
        if (running && curl_multi_poll(multi.get(), nullptr, 0, 60, nullptr) != CURLM_OK)
            throw TransportError("curl multi poll failed");
    }
    if (interrupted) throw Error("interrupted");
    int remaining = 0;
    auto msg = curl_multi_info_read(multi.get(), &remaining);
    if (!msg || msg->msg != CURLMSG_DONE) throw TransportError("missing HTTP completion");
    auto rc = msg->data.result;
    if (stream.failure) {
        try {
            std::rethrow_exception(stream.failure);
        } catch (const Json::parse_error&) {
            throw TransportError("invalid or incomplete SSE data");
        }
    }
    if (rc != CURLE_OK)
        throw TransportError(std::string("API connection failed: ") + curl_easy_strerror(rc));
    long status = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
    if (status < 200 || status >= 300) {
        auto detail = redact(std::move(stream.buffer), config.api_key);
        auto message = "HTTP " + std::to_string(status) + " " + clip(trim(detail), 480);
        if (status == 429 || status >= 500) throw TransportError(message);
        throw Error(message);
    }
    try {
        if (stream.plain)
            receive(Json::parse(stream.buffer));
        else
            stream.feed("\n\n");
    } catch (const Json::parse_error&) {
        throw TransportError("invalid or incomplete API response");
    }
}
}
