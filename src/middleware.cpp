#include "http/middleware.hpp"

#include "ascii.hpp"
#include "gzip.hpp"

#include <algorithm>
#include <format>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string_view>
#include <utility>

namespace http {

namespace {

template <typename Range, typename Project>
[[nodiscard]] std::string join(const Range& items, Project project) {
    std::string out;
    for (const auto& item : items) {
        if (!out.empty()) {
            out += ", ";
        }
        out += project(item);
    }
    return out;
}

[[nodiscard]] std::string join(const std::vector<std::string>& items) {
    return join(items, [](const std::string& item) { return std::string_view{item}; });
}

void require_tokens(const std::vector<std::string>& names, std::string_view option) {
    for (const std::string& name : names) {
        if (!detail::is_token(name)) {
            throw std::invalid_argument(
                std::format("CorsOptions::{}: invalid header name \"{}\"", option, name));
        }
    }
}

/// Adds `field` to the response's Vary header unless it is already listed
/// (or Vary is "*", which covers everything).
void add_vary(Response& response, std::string_view field) {
    const auto existing = response.headers.get("Vary");
    if (!existing) {
        response.headers.set("Vary", std::string{field});
        return;
    }
    std::string_view rest = *existing;
    while (!rest.empty()) {
        const auto [item, tail] = detail::split_once(rest, ',');
        const std::string_view name = detail::trim_ows(item);
        if (name == "*" || detail::iequals(name, field)) {
            return;
        }
        rest = tail;
    }
    response.headers.set("Vary", std::format("{}, {}", *existing, field));
}

/// CorsOptions, prepared once: the header values are joined up front.
struct CorsPolicy {
    std::vector<std::string> origins;
    bool any_origin = false;
    bool credentials = false;
    std::string methods;
    std::string headers;
    std::string exposed;
    std::string max_age;

    explicit CorsPolicy(CorsOptions options)
        : origins{std::move(options.allowed_origins)}
        , any_origin{std::ranges::find(origins, "*") != origins.end()}
        , credentials{options.allow_credentials}
        , methods{join(options.allowed_methods, [](Method m) { return to_string(m); })}
        , headers{join(options.allowed_headers)}
        , exposed{join(options.exposed_headers)}
        , max_age{options.max_age ? std::to_string(options.max_age->count()) : ""} {
        require_tokens(options.allowed_headers, "allowed_headers");
        require_tokens(options.exposed_headers, "exposed_headers");
        // Credentials name the requesting origin, so with "*" any website
        // could read responses meant for the user's own session: the
        // classic CORS misconfiguration. Origins must then be listed.
        if (any_origin && credentials) {
            throw std::invalid_argument(
                "CorsOptions: allow_credentials needs the origins listed, not \"*\"");
        }
    }

    [[nodiscard]] bool allows(std::string_view origin) const {
        return any_origin || std::ranges::find(origins, origin) != origins.end();
    }

    /// Whether responses name the requesting origin, rather than "*", and
    /// so differ by origin. (Credentials need listed origins, so they name
    /// it too.)
    [[nodiscard]] bool names_origin() const noexcept { return !any_origin; }

    [[nodiscard]] Response apply(const Request& request, const Next& next) const {
        const auto origin = request.headers.get("Origin");
        if (!origin || !allows(*origin)) {
            Response response = next(request);
            if (names_origin()) {
                // Another origin would have got a different response.
                add_vary(response, "Origin");
            }
            return response;
        }

        const bool preflight = request.method == Method::Options &&
                               request.headers.contains("Access-Control-Request-Method");
        Response response = preflight
                                ? Response{.status = Status::NoContent, .headers = {}, .body = {}}
                                : next(request);

        if (names_origin()) {
            response.headers.set("Access-Control-Allow-Origin", std::string{*origin});
            add_vary(response, "Origin");
        } else {
            response.headers.set("Access-Control-Allow-Origin", "*");
        }
        if (credentials) {
            response.headers.set("Access-Control-Allow-Credentials", "true");
        }

        if (preflight) {
            response.headers.set("Access-Control-Allow-Methods", methods);
            if (!headers.empty()) {
                response.headers.set("Access-Control-Allow-Headers", headers);
            }
            if (!max_age.empty()) {
                response.headers.set("Access-Control-Max-Age", max_age);
            }
            add_vary(response, "Access-Control-Request-Method");
            add_vary(response, "Access-Control-Request-Headers");
        } else if (!exposed.empty()) {
            response.headers.set("Access-Control-Expose-Headers", exposed);
        }
        return response;
    }
};

} // namespace

Router::MiddlewareFunction cors(CorsOptions options) {
    return [policy = CorsPolicy{std::move(options)}](const Request& request, Next next) {
        return policy.apply(request, next);
    };
}

namespace {

/// A q-value (RFC 9110, section 12.4.2) is above zero: "0", "0.", "0.0" and
/// so on are zero; anything else valid is not. Nullopt if malformed.
[[nodiscard]] std::optional<bool> qvalue_positive(std::string_view q) {
    const auto all_digits = [](std::string_view s, char only) {
        return s.size() <= 3 && std::ranges::all_of(s, [only](char c) {
                   return only == 0 ? detail::is_digit(c) : c == only;
               });
    };
    if (q.empty() || (q.front() != '0' && q.front() != '1')) {
        return std::nullopt;
    }
    const std::string_view fraction = q.size() > 1 ? q.substr(1) : std::string_view{};
    if (!fraction.empty() && !fraction.starts_with('.')) {
        return std::nullopt;
    }
    const std::string_view digits = fraction.empty() ? fraction : fraction.substr(1);
    if (q.front() == '1') {
        return all_digits(digits, '0') ? std::optional{true} : std::nullopt;
    }
    if (!all_digits(digits, 0)) {
        return std::nullopt;
    }
    return std::ranges::any_of(digits, [](char c) { return c != '0'; });
}

/// One element of Accept-Encoding: a coding and whether its weight is
/// above zero.
struct CodingElement {
    std::string_view name;
    bool accepted;
};

/// Parses "coding" or "coding;q=<qvalue>". Nullopt if empty or malformed.
[[nodiscard]] std::optional<CodingElement> parse_coding_element(std::string_view item) {
    const auto [name_part, params] = detail::split_once(item, ';');
    const std::string_view name = detail::trim_ows(name_part);
    if (name.empty()) {
        return std::nullopt;
    }
    const std::string_view param = detail::trim_ows(params);
    if (param.empty()) {
        return CodingElement{.name = name, .accepted = true}; // No weight: 1.
    }
    // The only parameter is the weight.
    const auto [key, value] = detail::split_once(param, '=');
    if (!detail::iequals(detail::trim_ows(key), "q")) {
        return std::nullopt;
    }
    const std::optional<bool> positive = qvalue_positive(detail::trim_ows(value));
    if (!positive) {
        return std::nullopt;
    }
    return CodingElement{.name = name, .accepted = *positive};
}

/// Whether `content_type`'s media type is one `types` lists (see
/// CompressionOptions::types).
[[nodiscard]] bool compressible(std::string_view content_type,
                                const std::vector<std::string>& types) {
    const std::string_view media_type =
        detail::trim_ows(detail::split_once(content_type, ';').first);
    return std::ranges::any_of(types, [media_type](const std::string& entry) {
        if (entry.ends_with('/')) {
            return media_type.size() > entry.size() &&
                   detail::iequals(media_type.substr(0, entry.size()), entry);
        }
        if (entry.starts_with('+')) {
            return media_type.size() > entry.size() &&
                   detail::iequals(media_type.substr(media_type.size() - entry.size()), entry);
        }
        return detail::iequals(media_type, entry);
    });
}

/// Whether a Cache-Control header says intermediaries must not change the
/// body (RFC 9111, section 5.2.2.6). The server's own compression honours it
/// too: whoever set it wants the bytes sent as they are.
[[nodiscard]] bool no_transform(const Response& response) {
    for (const HeaderField& field : response.headers) {
        if (!detail::iequals(field.name, "Cache-Control")) {
            continue;
        }
        std::string_view rest = field.value;
        while (!rest.empty()) {
            const auto [item, tail] = detail::split_once(rest, ',');
            if (detail::iequals(detail::trim_ows(item), "no-transform")) {
                return true;
            }
            rest = tail;
        }
    }
    return false;
}

/// Makes the response's ETag weak, if it has a strong one.
void weaken_etag(Response& response) {
    const auto etag = response.headers.get("ETag");
    if (etag && !etag->starts_with("W/")) {
        response.headers.set("ETag", "W/" + std::string{*etag});
    }
}

/// A 304 has no Content-Type to decide by, but RFC 9110 (section 15.4.5)
/// wants it to carry the ETag and Vary of the 200 it stands for. The
/// client's If-None-Match says which that was: if it holds the weak form of
/// the current tag, the client cached the compressed variant.
void match_cached_variant(const Request& request, Response& response) {
    const auto etag = response.headers.get("ETag");
    if (!etag || etag->starts_with("W/")) {
        return;
    }
    const std::string weak = "W/" + std::string{*etag};
    for (const HeaderField& field : request.headers) {
        if (detail::iequals(field.name, "If-None-Match") &&
            field.value.find(weak) != std::string::npos) {
            response.headers.set("ETag", weak);
            add_vary(response, "Accept-Encoding");
            return;
        }
    }
}

/// Replaces `stream` with one that gzips its pieces, flushing each.
[[nodiscard]] BodyStream gzip_stream(BodyStream stream, int level) {
    const auto encoder = std::make_shared<detail::GzipEncoder>(level);
    return [encoder, stream = std::move(stream),
            done = false]() mutable -> std::optional<std::string> {
        if (done) {
            return std::nullopt;
        }
        std::optional<std::string> piece = stream();
        if (!piece) {
            done = true;
            return encoder->finish();
        }
        return encoder->compress(*piece, true);
    };
}

} // namespace

bool accepts_encoding(const Request& request, std::string_view coding) {
    // x-gzip is an old alias of gzip that RFC 9110 still asks recipients to
    // treat as the same.
    const auto names_coding = [coding](std::string_view name) {
        return detail::iequals(name, coding) ||
               (detail::iequals(coding, "gzip") && detail::iequals(name, "x-gzip"));
    };
    // A coding listed twice is accepted if either says so, which keeps the
    // answer independent of the order of the elements. The same for "*".
    std::optional<bool> listed;
    std::optional<bool> star;
    for (const HeaderField& field : request.headers) {
        if (!detail::iequals(field.name, "Accept-Encoding")) {
            continue;
        }
        for (std::string_view rest = field.value; !rest.empty();) {
            const auto [item, tail] = detail::split_once(rest, ',');
            rest = tail;
            const auto element = parse_coding_element(item);
            if (!element) {
                continue; // Empty or malformed: ignore that element.
            }
            if (names_coding(element->name)) {
                listed = listed.value_or(false) || element->accepted;
            } else if (element->name == "*") {
                star = star.value_or(false) || element->accepted;
            }
        }
    }
    return listed.value_or(star.value_or(false));
}

Router::MiddlewareFunction compression(CompressionOptions options) {
    if (options.level < 1 || options.level > 9) {
        throw std::invalid_argument(std::format("compression level {} is not 1-9", options.level));
    }
    return [options = std::move(options)](const Request& request, Next next) {
        Response response = next(request);
        if (response.status == Status::NotModified) {
            match_cached_variant(request, response);
            return response;
        }

        const bool streamed = static_cast<bool>(response.stream);
        const bool eligible =
            allows_body(response.status) && !response.headers.contains("Content-Encoding") &&
            // A part's Content-Range counts bytes of the uncompressed file.
            !response.headers.contains("Content-Range") &&
            compressible(response.headers.get("Content-Type").value_or(""), options.types) &&
            (streamed ? response.stream_size.value_or(options.min_size) : response.body.size()) >=
                options.min_size &&
            !no_transform(response);
        if (!eligible) {
            return response;
        }
        // From here, the answer depends on Accept-Encoding.
        add_vary(response, "Accept-Encoding");
        if (!accepts_encoding(request, "gzip")) {
            return response;
        }

        if (streamed) {
            response.stream = gzip_stream(std::move(response.stream), options.level);
            response.stream_size.reset(); // Unknown until it has been compressed.
        } else {
            std::string compressed = detail::gzip(response.body, options.level);
            if (compressed.size() >= response.body.size()) {
                return response; // Didn't help: incompressible data.
            }
            response.body = std::move(compressed);
        }
        response.headers.set("Content-Encoding", "gzip");
        weaken_etag(response);
        // Ranges are served from the uncompressed bytes, so offering them
        // for the gzipped body would be wrong. (A client resuming with
        // If-Range and the weak ETag gets the whole file, uncompressed.)
        response.headers.remove("Accept-Ranges");
        return response;
    };
}

Router::MiddlewareFunction server_timing() {
    return [](const Request& request, Next next) {
        const auto start = std::chrono::steady_clock::now();
        Response response = next(request);
        const std::chrono::duration<double, std::milli> elapsed =
            std::chrono::steady_clock::now() - start;
        // Added rather than set, to keep any metrics the handler reported.
        response.headers.add("Server-Timing", std::format("app;dur={:.3f}", elapsed.count()));
        return response;
    };
}

} // namespace http
