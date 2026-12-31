#include "protocol/auth.hpp"
#include "protocol/protocol.hpp"
#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <ctime>
#include <curl/curl.h>
#include <memory>
#include <mutex>

namespace kilncode {
namespace {
using SteadyClock = std::chrono::steady_clock;

void ensure_curl_init() {
    static std::once_flag once;
    std::call_once(once, [] {
        if (curl_global_init(CURL_GLOBAL_DEFAULT) != 0)
            throw Error("curl global initialization failed");
    });
}

std::string lower_ascii(std::string_view s) {
    std::string out(s);
    std::transform(out.begin(), out.end(), out.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return out;
}

std::string redact_variant(std::string text, std::string_view secret) {
    if (secret.size() < 4) return text;
    text = redact(std::move(text), secret);
    auto encoded = url_encode(secret);
    if (encoded != secret && encoded.size() >= 4) {
        text = redact(std::move(text), encoded);
        auto lower_enc = lower_ascii(encoded);
        if (lower_enc != encoded) text = redact(std::move(text), lower_enc);
    }
    auto escaped = dump(Json(std::string(secret)));
    if (escaped.size() >= 6) {
        auto inner = std::string_view(escaped).substr(1, escaped.size() - 2);
        if (inner != secret) text = redact(std::move(text), inner);
    }
    return text;
}

std::string redact_many(std::string text, const std::string& primary,
                        const std::vector<std::string>& extras) {
    for (const auto& secret : extras)
        text = redact_variant(std::move(text), secret);
    if (!primary.empty()) text = redact_variant(std::move(text), primary);
    return text;
}

bool is_retryable_status(long status) {
    return status == 408 || status == 429 || (status >= 500 && status != 501 && status != 505);
}

std::string endpoint(const TransportOptions& config) {
    std::string url = config.base_url;
    while (url.ends_with('/'))
        url.pop_back();
    validate_url(url, config.allow_internal_http, false);
    if (!config.endpoint_path.empty()) {
        std::string path = config.endpoint_path;
        if (!path.starts_with('/')) path.insert(path.begin(), '/');
        url += path;
        validate_url(url, config.allow_internal_http, false);
    } else {
        if (config.append_v1 && !url.ends_with("/v1")) url += "/v1";
        url += (config.protocol == ProtocolKind::OpenAIResponses ? "/responses" : "/messages");
    }
    if (!config.query_suffix.empty()) url += "?" + config.query_suffix;
    return url;
}

bool parse_nonneg_double(std::string_view sv, double& out) {
    if (sv.empty() || sv.size() > 32) return false;
    bool dot = false, digit = false;
    for (unsigned char c : sv) {
        if (c >= '0' && c <= '9') {
            digit = true;
        } else if (c == '.' && !dot) {
            dot = true;
        } else {
            return false;
        }
    }
    if (!digit) return false;
    std::string s(sv);
    char* end = nullptr;
    double val = std::strtod(s.c_str(), &end);
    if (!end || *end != '\0' || !std::isfinite(val) || val < 0.0) return false;
    out = val;
    return true;
}

struct ResponseHeaders {
    std::optional<int> retry_after_ms;
    bool has_retry_after_ms_header = false;
    bool cf_mitigated = false;
    static size_t write(char* ptr, size_t size, size_t count, void* userdata) noexcept {
        size_t bytes = size * count;
        try {
            auto& self = *static_cast<ResponseHeaders*>(userdata);
            std::string_view line(ptr, bytes);
            auto colon = line.find(':');
            if (colon == std::string_view::npos) return bytes;
            auto name = lower_ascii(trim(line.substr(0, colon)));
            auto val = trim(line.substr(colon + 1));
            if (name == "retry-after-ms") {
                double ms_val = 0.0;
                if (parse_nonneg_double(val, ms_val)) {
                    self.retry_after_ms =
                        static_cast<int>(std::clamp(std::ceil(ms_val), 0.0, 300000.0));
                    self.has_retry_after_ms_header = true;
                }
            } else if (name == "retry-after" && !self.has_retry_after_ms_header) {
                double secs = 0.0;
                if (parse_nonneg_double(val, secs)) {
                    double ms = std::clamp(secs * 1000.0, 0.0, 300000.0);
                    self.retry_after_ms = static_cast<int>(std::ceil(ms));
                } else if (!val.empty()) {
                    time_t target = curl_getdate(val.c_str(), nullptr);
                    if (target != static_cast<time_t>(-1)) {
                        double diff = std::difftime(target, std::time(nullptr));
                        double ms = diff > 0.0 ? std::clamp(diff * 1000.0, 0.0, 300000.0) : 0.0;
                        self.retry_after_ms = static_cast<int>(std::ceil(ms));
                    }
                }
            } else if (name == "cf-mitigated" && !val.empty()) {
                self.cf_mitigated = true;
            }
        } catch (...) {
        }
        return bytes;
    }
};

bool is_rate_limited_403(const ResponseHeaders& hdrs, std::string_view body) {
    if (hdrs.retry_after_ms.has_value() || hdrs.cf_mitigated) return true;
    const auto low = lower_ascii(body);
    for (std::string_view marker :
         {"rate_limit", "rate limit", "too many requests", "too_many_requests", "throttl",
          "concurrency limit"}) {
        if (low.find(marker) != std::string::npos) return true;
    }
    return false;
}

struct Stream {
    CURL* curl;
    std::function<void(const Json&, const std::string&)> receive;
    std::function<bool()> done;
    std::exception_ptr failure;
    std::string buffer;
    std::string data;
    std::string event_type;
    size_t total = 0;
    size_t scan_offset = 0;
    bool plain = false;
    bool sse_started = false;
    bool bom_checked = false;
    bool has_data = false;
    SteadyClock::time_point last_data_at = SteadyClock::now();
    SteadyClock::time_point last_content_at = SteadyClock::now();

    void dispatch() {
        const bool had = has_data;
        std::string ev_type = std::move(event_type);
        std::string ev_data = std::move(data);
        event_type.clear();
        data.clear();
        has_data = false;
        if (!had || ev_data.empty() || ev_data == "[DONE]") return;
        const auto now = SteadyClock::now();
        last_data_at = now;
        auto parsed = Json::parse(ev_data);
        const bool is_ping =
            ev_type == "ping" || (parsed.is_object() && parsed.contains("type") &&
                                  parsed.at("type").is_string() && parsed.at("type") == "ping");
        if (!is_ping) last_content_at = now;
        receive(parsed, ev_type);
    }

    void process_line(std::string_view line) {
        if (line.empty()) {
            dispatch();
        } else if (line.starts_with(':')) {
            last_data_at = SteadyClock::now();
        } else if (line.starts_with("event:")) {
            line.remove_prefix(6);
            if (line.starts_with(' ')) line.remove_prefix(1);
            event_type = std::string(line);
            last_data_at = SteadyClock::now();
        } else if (line.starts_with("data:")) {
            line.remove_prefix(5);
            if (line.starts_with(' ')) line.remove_prefix(1);
            if (has_data) data.push_back('\n');
            data += line;
            has_data = true;
            last_data_at = SteadyClock::now();
        }
    }

    void feed(std::string_view chunk) {
        if (done && done()) return;
        total += chunk.size();
        if (total > 16 * 1024 * 1024) throw Error("API response exceeds 16 MiB");
        buffer.append(chunk);
        long status = 0;
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
        if (status < 200 || status >= 300) return;
        if (plain) {
            const auto now = SteadyClock::now();
            last_data_at = now;
            last_content_at = now;
            return;
        }
        if (!bom_checked) {
            if (buffer.size() < 3) {
                if (buffer.starts_with("\xEF") &&
                    (buffer.size() == 1 || buffer[1] == static_cast<char>(0xBB)))
                    return;
                bom_checked = true;
            } else {
                if (buffer.starts_with("\xEF\xBB\xBF")) buffer.erase(0, 3);
                bom_checked = true;
            }
        }
        if (!sse_started) {
            auto first = buffer.find_first_not_of("\r\n\t ");
            if (first == buffer.npos) {
                // Both formats allow leading blank lines. Decide only after seeing data.
                buffer.clear();
                return;
            }
            if (buffer[first] == '{') {
                plain = true;
                const auto now = SteadyClock::now();
                last_data_at = now;
                last_content_at = now;
                return;
            }
            sse_started = true;
        }
        size_t start = 0;
        size_t search_from = scan_offset;
        bool deferred_cr = false;
        while (start < buffer.size()) {
            auto pos = buffer.find_first_of("\r\n", search_from);
            if (pos == buffer.npos) break;
            if (buffer[pos] == '\r' && pos + 1 == buffer.size()) {
                // Wait for the next chunk so a split CRLF does not double-dispatch.
                deferred_cr = true;
                break;
            }
            std::string_view line(buffer.data() + start, pos - start);
            process_line(line);
            if (done && done()) {
                buffer.clear();
                scan_offset = 0;
                return;
            }
            if (buffer[pos] == '\r' && pos + 1 < buffer.size() && buffer[pos + 1] == '\n')
                start = pos + 2;
            else
                start = pos + 1;
            search_from = start;
        }
        if (start > 0) buffer.erase(0, start);
        scan_offset = deferred_cr ? (buffer.size() - 1) : buffer.size();
    }

    void flush_eof() {
        // At EOF no further chunk can arrive, so flush any trailing bare '\r'.
        size_t start = 0;
        while (start < buffer.size()) {
            auto pos = buffer.find_first_of("\r\n", start);
            if (pos == buffer.npos) break;
            process_line(std::string_view(buffer.data() + start, pos - start));
            if (buffer[pos] == '\r' && pos + 1 < buffer.size() && buffer[pos + 1] == '\n')
                start = pos + 2;
            else
                start = pos + 1;
        }
        if (start > 0) buffer.erase(0, start);
        scan_offset = 0;
        if (!buffer.empty()) {
            auto tail = trim(buffer);
            if (tail.empty() || buffer.starts_with(':') || tail == "data: [DONE]" ||
                tail == "data:[DONE]") {
                buffer.clear();
            } else {
                throw TransportError("truncated SSE frame at EOF");
            }
        }
        if (has_data) {
            if (data == "[DONE]") {
                has_data = false;
                data.clear();
                event_type.clear();
            } else {
                throw TransportError("truncated SSE frame at EOF");
            }
        }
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

struct RawBuffer {
    std::string data;
    std::exception_ptr failure;
    bool too_large = false;
    static size_t write(char* ptr, size_t size, size_t count, void* userdata) noexcept {
        auto& self = *static_cast<RawBuffer*>(userdata);
        try {
            size_t bytes = size * count;
            if (self.data.size() + bytes > 4 * 1024 * 1024) {
                self.too_large = true;
                return 0;
            }
            self.data.append(ptr, bytes);
            return bytes;
        } catch (...) {
            self.failure = std::current_exception();
            return 0;
        }
    }
};

struct ProgressCtx {
    const std::function<bool()>* should_preempt = nullptr;
    const std::function<bool()>* done = nullptr;
    bool preempted = false;
};

int progress(void* userdata, curl_off_t, curl_off_t, curl_off_t, curl_off_t) {
    if (interrupted) return 1;
    if (auto* ctx = static_cast<ProgressCtx*>(userdata); ctx) {
        if (ctx->done && *ctx->done && (*ctx->done)()) return 0;
        if (ctx->should_preempt && *ctx->should_preempt && (*ctx->should_preempt)()) {
            ctx->preempted = true;
            return 1;
        }
    }
    return 0;
}

struct Headers {
    curl_slist* head = nullptr;
    Headers() = default;
    Headers(const Headers&) = delete;
    Headers& operator=(const Headers&) = delete;
    ~Headers() { curl_slist_free_all(head); }
    void add(const std::string& line) {
        auto* next = curl_slist_append(head, line.c_str());
        if (!next) throw std::bad_alloc();
        head = next;
    }
};

// Reuses persistent CURLM* + CURL* handles across steps so libcurl keeps TCP+TLS
// connections pooled. Concurrent callers fall back to isolated handles without blocking.
class HttpClient {
    std::mutex mu_;
    CURLM* multi_ = nullptr;
    CURL* easy_ = nullptr;
    bool in_use_ = false;

  public:
    struct Lease {
        HttpClient* owner = nullptr;
        CURLM* multi = nullptr;
        CURL* easy = nullptr;
        bool pooled = false;
        Lease() = default;
        Lease(const Lease&) = delete;
        Lease& operator=(const Lease&) = delete;
        Lease(Lease&& other) noexcept
            : owner(other.owner), multi(other.multi), easy(other.easy), pooled(other.pooled) {
            other.owner = nullptr;
            other.multi = nullptr;
            other.easy = nullptr;
            other.pooled = false;
        }
        Lease& operator=(Lease&&) = delete;
        ~Lease() {
            if (pooled && owner) {
                owner->release(easy);
            } else {
                if (easy) curl_easy_cleanup(easy);
                if (multi) curl_multi_cleanup(multi);
            }
        }
    };

    HttpClient() = default;
    HttpClient(const HttpClient&) = delete;
    HttpClient& operator=(const HttpClient&) = delete;
    ~HttpClient() {
        std::lock_guard lock(mu_);
        if (easy_) curl_easy_cleanup(easy_);
        if (multi_) curl_multi_cleanup(multi_);
        easy_ = nullptr;
        multi_ = nullptr;
    }

    Lease acquire() {
        ensure_curl_init();
        std::lock_guard lock(mu_);
        if (!in_use_) {
            if (!multi_) {
                multi_ = curl_multi_init();
                if (multi_) curl_multi_setopt(multi_, CURLMOPT_MAXCONNECTS, 8L);
            }
            if (!easy_) easy_ = curl_easy_init();
            if (!multi_ || !easy_) throw Error("curl initialization failed");
            curl_easy_reset(easy_);
            in_use_ = true;
            Lease lease;
            lease.owner = this;
            lease.multi = multi_;
            lease.easy = easy_;
            lease.pooled = true;
            return lease;
        }
        Lease lease;
        lease.multi = curl_multi_init();
        lease.easy = curl_easy_init();
        if (!lease.multi || !lease.easy) throw Error("curl initialization failed");
        return lease;
    }

    void release(CURL* easy) {
        std::lock_guard lock(mu_);
        if (easy == easy_) {
            curl_easy_reset(easy_);
            in_use_ = false;
        }
    }
};

HttpClient& default_http_client() {
    static HttpClient client;
    return client;
}

bool drive_multi(CURLM* multi, CURL* curl, const std::function<void()>& pump, CURLcode& out_rc,
                 const std::function<bool()>& stalled = {},
                 const std::function<bool()>& done = {},
                 const std::function<bool()>& should_preempt = {},
                 const ProgressCtx* progress_ctx = nullptr) {
    if (curl_multi_add_handle(multi, curl) != CURLM_OK)
        throw Error("curl multi initialization failed");
    struct Detach {
        CURLM* multi;
        CURL* easy;
        ~Detach() { curl_multi_remove_handle(multi, easy); }
    } detach{multi, curl};
    int running = 1;
    bool finished_early = false;
    while (running && !interrupted) {
        if (pump) pump();
        if (interrupted) break;
        if (done && done()) {
            finished_early = true;
            break;
        }
        if (should_preempt && should_preempt()) throw SteeringPreempted("steering preempted");
        if (stalled && stalled()) throw TransportError("SSE stream stalled without data events");
        if (curl_multi_perform(multi, &running) != CURLM_OK)
            throw TransportError("curl multi transfer failed");
        if (pump) pump();
        if (interrupted) break;
        if (done && done()) {
            finished_early = true;
            break;
        }
        if ((progress_ctx && progress_ctx->preempted) ||
            (should_preempt && should_preempt()))
            throw SteeringPreempted("steering preempted");
        if (running && curl_multi_poll(multi, nullptr, 0, 20, nullptr) != CURLM_OK)
            throw TransportError("curl multi poll failed");
    }
    if (finished_early) {
        // Brief non-blocking tail drain (up to 40ms) so clean HTTP/1.1 keep-alive /
        // HTTP/2 EOF completes and libcurl returns the socket to the connection pool.
        if (running > 0) {
            const auto deadline = SteadyClock::now() + std::chrono::milliseconds(40);
            while (running > 0 && !interrupted) {
                if (curl_multi_perform(multi, &running) != CURLM_OK) break;
                if (running == 0) break;
                const auto now = SteadyClock::now();
                if (now >= deadline) break;
                const int wait_ms = static_cast<int>(
                    std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count());
                if (wait_ms <= 0) break;
                if (curl_multi_poll(multi, nullptr, 0, std::min(10, wait_ms), nullptr) != CURLM_OK)
                    break;
            }
        }
        if (running == 0) {
            int remaining = 0;
            while (auto* msg = curl_multi_info_read(multi, &remaining)) (void)msg;
        }
        out_rc = CURLE_OK;
        return true;
    }
    if (interrupted) throw Cancelled("interrupted");
    if (progress_ctx && progress_ctx->preempted) throw SteeringPreempted("steering preempted");
    int remaining = 0;
    CURLMsg* msg = nullptr;
    while (auto* cur = curl_multi_info_read(multi, &remaining)) {
        if (cur->easy_handle == curl && cur->msg == CURLMSG_DONE) msg = cur;
    }
    if (!msg) throw TransportError("missing HTTP completion");
    out_rc = msg->data.result;
    return false;
}
} // namespace

Json http_get_json(const std::string& url,
                   const std::vector<std::pair<std::string, std::string>>& extra_headers,
                   bool allow_internal_http, const std::vector<std::string>& secret_values,
                   const std::function<void()>& pump) {
    auto lease = default_http_client().acquire();
    std::string clean_url = url;
    if (clean_url.find('?') == std::string::npos) {
        while (clean_url.ends_with('/'))
            clean_url.pop_back();
    }
    validate_url(clean_url, allow_internal_http, true);
    Headers headers;
    headers.add("Accept: application/json");
    for (const auto& [name, val] : extra_headers)
        headers.add(name + ": " + val);
    RawBuffer buf;
    ResponseHeaders retry_after;
    ProgressCtx progress_ctx;
    auto* curl = lease.easy;
    curl_easy_setopt(curl, CURLOPT_URL, clean_url.c_str());
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "kilncode/" KILNCODE_VERSION);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers.head);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 10L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 20L);
    curl_easy_setopt(curl, CURLOPT_TCP_KEEPALIVE, 1L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, RawBuffer::write);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &buf);
    curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, ResponseHeaders::write);
    curl_easy_setopt(curl, CURLOPT_HEADERDATA, &retry_after);
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, progress);
    curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &progress_ctx);
    CURLcode rc = CURLE_OK;
    drive_multi(lease.multi, curl, pump, rc);
    if (buf.too_large) throw Error("connector response too large");
    if (buf.failure) std::rethrow_exception(buf.failure);
    if (rc != CURLE_OK)
        throw TransportError(redact_many(std::string("connector discovery failed: ") +
                                             curl_easy_strerror(rc),
                                         "", secret_values));
    long status = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
    if (status < 200 || status >= 300) {
        auto detail = redact_many(std::move(buf.data), "", secret_values);
        auto message = "connector discovery HTTP " + std::to_string(status) + " " +
                       clip(trim(detail), 480);
        if (is_retryable_status(status)) throw TransportError(message, retry_after.retry_after_ms);
        throw Error(message);
    }
    if (buf.data.starts_with("\xEF\xBB\xBF")) buf.data.erase(0, 3);
    auto parsed = Json::parse(buf.data, nullptr, false);
    if (parsed.is_discarded()) throw Error("connector discovery did not return valid JSON");
    return parsed;
}

void post(const TransportOptions& config, const Json& body,
          const std::function<void(const Json&, const std::string&)>& receive,
          const std::function<bool()>& done,
          const std::function<bool()>& should_preempt) {
    auto lease = default_http_client().acquire();
    auto url = endpoint(config);
    auto has_bad_secret_char = [](std::string_view s) {
        for (unsigned char c : s)
            if (c <= 0x20 || c >= 0x7f) return true;
        return false;
    };
    if ((!config.anonymous && config.api_key.empty()) || has_bad_secret_char(config.api_key))
        throw Error(config.auth_label.empty() ? "请设置有效的 KILNCODE_API_KEY"
                                              : "请设置有效的 " + config.auth_label);
    Headers headers;
    headers.add("Content-Type: application/json");
    headers.add("Accept: text/event-stream, application/json");
    headers.add("Expect:");
    for (const auto& [name, val] : config.headers)
        headers.add(name + ": " + val);
    auto payload = dump(body);
    Stream stream{nullptr, receive, done, {}, {}, {}, {}};
    ResponseHeaders retry_after;
    ProgressCtx progress_ctx{should_preempt ? &should_preempt : nullptr, done ? &done : nullptr,
                             false};
    auto* curl = lease.easy;
    stream.curl = curl;
    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "kilncode/" KILNCODE_VERSION);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, payload.c_str());
    curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE_LARGE, static_cast<curl_off_t>(payload.size()));
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers.head);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 15L);
    // Avoid aborting active slow reasoning streams; cancel only on 180s stall or 30m hard ceiling.
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_LIMIT, 1L);
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_TIME, 180L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 1800L);
    curl_easy_setopt(curl, CURLOPT_TCP_KEEPALIVE, 1L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, Stream::write);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &stream);
    curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, ResponseHeaders::write);
    curl_easy_setopt(curl, CURLOPT_HEADERDATA, &retry_after);
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, progress);
    curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &progress_ctx);
    CURLcode rc = CURLE_OK;
    const bool stopped_early = drive_multi(
        lease.multi, curl, config.pump, rc,
        [&] {
            const auto now = SteadyClock::now();
            return (now - stream.last_data_at > std::chrono::seconds(180)) ||
                   (now - stream.last_content_at > std::chrono::seconds(600));
        },
        done, should_preempt, &progress_ctx);
    if (stream.failure) {
        try {
            std::rethrow_exception(stream.failure);
        } catch (const Json::exception&) {
            throw TransportError("invalid or incomplete SSE data");
        }
    }
    if (rc != CURLE_OK)
        throw TransportError(redact_many(std::string("API connection failed: ") +
                                             curl_easy_strerror(rc),
                                         config.api_key, config.secret_values));
    long status = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
    if (status < 200 || status >= 300) {
        auto detail = redact_many(std::move(stream.buffer), config.api_key, config.secret_values);
        auto message = "HTTP " + std::to_string(status) + " " + clip(trim(detail), 480);
        if (status == 401) throw AuthenticationError(message);
        if (status == 403) {
            if (is_rate_limited_403(retry_after, detail))
                throw TransportError(message, retry_after.retry_after_ms);
            throw AuthenticationError(message);
        }
        if (is_retryable_status(status)) throw TransportError(message, retry_after.retry_after_ms);
        throw Error(message);
    }
    try {
        if (stream.plain) {
            receive(Json::parse(stream.buffer), "");
        } else if (!stopped_early) {
            stream.flush_eof();
        }
    } catch (const Json::exception&) {
        throw TransportError("invalid or incomplete API response");
    }
}
}
