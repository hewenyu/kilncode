#include "protocol/auth.hpp"
#include "protocol/protocol.hpp"
#include <algorithm>
#include <cctype>
#include <charconv>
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

void validate_url(const std::string& url, bool allow_internal_http, bool allow_query = false) {
    if (url.empty() || url.find_first_of("#\r\n\t ") != url.npos ||
        (!allow_query && url.find('?') != url.npos))
        throw Error("invalid base_url");
    std::unique_ptr<CURLU, decltype(&curl_url_cleanup)> parsed(curl_url(), curl_url_cleanup);
    if (!parsed || curl_url_set(parsed.get(), CURLUPART_URL, url.c_str(), 0) != CURLUE_OK)
        throw Error("invalid base_url");
    auto get_part = [&](CURLUPart which) -> std::string {
        char* val = nullptr;
        if (curl_url_get(parsed.get(), which, &val, 0) != CURLUE_OK || !val) return {};
        std::string out(val);
        curl_free(val);
        return out;
    };
    if (!get_part(CURLUPART_USER).empty() || !get_part(CURLUPART_PASSWORD).empty())
        throw Error("invalid base_url");
    auto scheme = lower_ascii(get_part(CURLUPART_SCHEME));
    auto host = lower_ascii(get_part(CURLUPART_HOST));
    if (host.empty()) throw Error("invalid base_url");
    // Validate optional port explicitly.
    char* port_ptr = nullptr;
    auto port_rc = curl_url_get(parsed.get(), CURLUPART_PORT, &port_ptr, 0);
    if (port_rc == CURLUE_OK && port_ptr) {
        std::string_view pv(port_ptr);
        int port_num = 0;
        auto pr = std::from_chars(pv.data(), pv.data() + pv.size(), port_num);
        curl_free(port_ptr);
        if (pr.ec != std::errc{} || pr.ptr != pv.data() + pv.size() || port_num < 1 ||
            port_num > 65535)
            throw Error("invalid base_url");
    }
    bool loopback = host == "127.0.0.1" || host == "localhost" || host == "::1" || host == "[::1]";
    bool internal = allow_internal_http && is_internal_http_host(host);
    if (scheme != "https" && !(scheme == "http" && (loopback || internal)))
        throw Error("base_url must use HTTPS (except localhost)");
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

struct RetryAfterHeader {
    int retry_after_ms = 0;
    static size_t write(char* ptr, size_t size, size_t count, void* userdata) noexcept {
        size_t bytes = size * count;
        try {
            auto& self = *static_cast<RetryAfterHeader*>(userdata);
            std::string_view line(ptr, bytes);
            auto colon = line.find(':');
            if (colon == std::string_view::npos) return bytes;
            auto name = lower_ascii(trim(line.substr(0, colon)));
            auto val = trim(line.substr(colon + 1));
            if (name == "retry-after-ms") {
                double ms_val = 0.0;
                if (parse_nonneg_double(val, ms_val)) {
                    self.retry_after_ms = static_cast<int>(std::clamp(std::ceil(ms_val), 0.0, 120000.0));
                }
            } else if (name == "retry-after") {
                double secs = 0.0;
                if (parse_nonneg_double(val, secs)) {
                    double ms = std::clamp(secs * 1000.0, 0.0, 120000.0);
                    self.retry_after_ms = static_cast<int>(std::ceil(ms));
                } else if (!val.empty()) {
                    time_t target = curl_getdate(val.c_str(), nullptr);
                    if (target != static_cast<time_t>(-1)) {
                        double diff = std::difftime(target, std::time(nullptr));
                        if (diff > 0.0) {
                            double ms = std::clamp(diff * 1000.0, 0.0, 120000.0);
                            self.retry_after_ms = static_cast<int>(std::ceil(ms));
                        }
                    }
                }
            }
        } catch (...) {
        }
        return bytes;
    }
};

struct Stream {
    CURL* curl;
    std::function<void(const Json&, const std::string&)> receive;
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

    void dispatch() {
        const bool had = has_data;
        std::string ev_type = std::move(event_type);
        std::string ev_data = std::move(data);
        event_type.clear();
        data.clear();
        has_data = false;
        if (!had || ev_data.empty() || ev_data == "[DONE]") return;
        last_data_at = SteadyClock::now();
        auto parsed = Json::parse(ev_data);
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
        total += chunk.size();
        if (total > 16 * 1024 * 1024) throw Error("API response exceeds 16 MiB");
        buffer.append(chunk);
        long status = 0;
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
        if (status < 200 || status >= 300) return;
        if (plain) {
            last_data_at = SteadyClock::now();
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
                last_data_at = SteadyClock::now();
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

int progress(void*, curl_off_t, curl_off_t, curl_off_t, curl_off_t) {
    return interrupted ? 1 : 0;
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

bool drive_multi(CURL* curl, const std::function<void()>& pump, CURLcode& out_rc,
                 const std::function<bool()>& stalled = {},
                 const std::function<bool()>& done = {}) {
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
        if (pump) pump();
        if (done && done()) return true;
        if (stalled && stalled()) throw TransportError("SSE stream stalled without data events");
        if (curl_multi_perform(multi.get(), &running) != CURLM_OK)
            throw TransportError("curl multi transfer failed");
        if (running && done && done()) return true;
        if (running && curl_multi_poll(multi.get(), nullptr, 0, 60, nullptr) != CURLM_OK)
            throw TransportError("curl multi poll failed");
    }
    if (interrupted) throw Cancelled("interrupted");
    int remaining = 0;
    auto msg = curl_multi_info_read(multi.get(), &remaining);
    if (!msg || msg->msg != CURLMSG_DONE) throw TransportError("missing HTTP completion");
    out_rc = msg->data.result;
    return false;
}
} // namespace

// Preview the same request path without resolving credentials or adding a query.
std::string api_key_endpoint(const std::string& url, ProtocolKind protocol, const AuthSpec& auth) {
    ensure_curl_init();
    TransportOptions target;
    target.base_url = url;
    target.protocol = protocol;
    target.endpoint_path = auth.endpoint_path;
    target.append_v1 = auth.append_v1;
    return endpoint(target);
}

void validate_base_url(const std::string& url) {
    ensure_curl_init();
    validate_url(url, false);
}

Json http_get_json(const std::string& url,
                   const std::vector<std::pair<std::string, std::string>>& extra_headers,
                   bool allow_internal_http, const std::vector<std::string>& secret_values,
                   const std::function<void()>& pump) {
    ensure_curl_init();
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
    RetryAfterHeader retry_after;
    std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> handle(curl_easy_init(), curl_easy_cleanup);
    auto* curl = handle.get();
    if (!curl) throw Error("curl initialization failed");
    curl_easy_setopt(curl, CURLOPT_URL, clean_url.c_str());
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "kilncode/" KILNCODE_VERSION);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers.head);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 10L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 20L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, RawBuffer::write);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &buf);
    curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, RetryAfterHeader::write);
    curl_easy_setopt(curl, CURLOPT_HEADERDATA, &retry_after);
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, progress);
    CURLcode rc = CURLE_OK;
    drive_multi(curl, pump, rc);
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
          const std::function<bool()>& done) {
    ensure_curl_init();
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
    Stream stream{nullptr, receive, {}, {}, {}, {}};
    RetryAfterHeader retry_after;
    std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> handle(curl_easy_init(), curl_easy_cleanup);
    auto* curl = handle.get();
    if (!curl) throw Error("curl initialization failed");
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
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, Stream::write);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &stream);
    curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, RetryAfterHeader::write);
    curl_easy_setopt(curl, CURLOPT_HEADERDATA, &retry_after);
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, progress);
    CURLcode rc = CURLE_OK;
    const bool stopped_early = drive_multi(
        curl, config.pump, rc,
        [&] { return SteadyClock::now() - stream.last_data_at > std::chrono::seconds(180); },
        done);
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
        if (status == 401 || status == 403) throw AuthenticationError(message);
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
