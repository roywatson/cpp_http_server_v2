#include "http/response.hpp"

#include "ascii.hpp"
#include "current_date.hpp"

#include <algorithm>
#include <chrono>
#include <format>
#include <iterator>
#include <stdexcept>
#include <utility>

namespace http {

using detail::iequals;
using detail::is_field_value_char;
using detail::is_token;

namespace {

[[nodiscard]] Response with_body(Status status, std::string body, std::string content_type) {
    Response response{.status = status, .headers = {}, .body = std::move(body)};
    response.headers.set("Content-Type", std::move(content_type));
    return response;
}

void validate_field(const HeaderField& field) {
    if (!is_token(field.name)) {
        throw std::invalid_argument(std::format("invalid header name: \"{}\"", field.name));
    }
    if (!std::ranges::all_of(field.value, is_field_value_char)) {
        throw std::invalid_argument(
            std::format("invalid character in value of header \"{}\"", field.name));
    }
}

} // namespace

Response Response::text(Status status, std::string body) {
    return with_body(status, std::move(body), "text/plain; charset=utf-8");
}

Response Response::html(Status status, std::string body) {
    return with_body(status, std::move(body), "text/html; charset=utf-8");
}

Response Response::json(Status status, std::string body) {
    return with_body(status, std::move(body), "application/json");
}

Response Response::error(Status status) {
    return text(status, std::format("{} {}\n", code(status), reason_phrase(status)));
}

Response Response::streaming(Status status, std::string content_type, BodyStream stream,
                             std::optional<std::uint64_t> size) {
    Response response{.status = status,
                      .headers = {},
                      .body = {},
                      .stream = std::move(stream),
                      .stream_size = size};
    response.headers.set("Content-Type", std::move(content_type));
    return response;
}

Framing default_framing(const Response& response) noexcept {
    return response.stream && !response.stream_size ? Framing::Chunked : Framing::ContentLength;
}

std::string serialize_head(const Response& response, Framing framing) {
    std::string out =
        std::format("HTTP/1.1 {} {}\r\n", code(response.status), reason_phrase(response.status));
    const auto sink = std::back_inserter(out);

    for (const HeaderField& field : response.headers) {
        if (iequals(field.name, "Content-Length") || iequals(field.name, "Transfer-Encoding")) {
            continue; // Framing is decided below, never by the handler.
        }
        validate_field(field);
        std::format_to(sink, "{}: {}\r\n", field.name, field.value);
    }

    if (allows_body(response.status)) {
        switch (framing) {
        case Framing::ContentLength:
            std::format_to(sink, "Content-Length: {}\r\n",
                           response.stream ? response.stream_size.value_or(0)
                                           : response.body.size());
            break;
        case Framing::Chunked:
            out += "Transfer-Encoding: chunked\r\n";
            break;
        case Framing::CloseDelimited:
            break;
        }
    }
    if (!response.headers.contains("Date")) {
        std::format_to(sink, "Date: {}\r\n", detail::current_http_date());
    }

    out += "\r\n";
    return out;
}

std::string serialize_head(const Response& response) {
    return serialize_head(response, default_framing(response));
}

std::string serialize(const Response& response) {
    std::string out = serialize_head(response);
    if (!allows_body(response.status)) {
        return out;
    }
    if (!response.stream) {
        return out + response.body;
    }
    if (response.stream_size) {
        const std::size_t head_size = out.size();
        while (auto piece = response.stream()) {
            out += *piece;
        }
        if (out.size() - head_size != *response.stream_size) {
            throw std::length_error("body stream produced a body of another size than declared");
        }
        return out;
    }
    while (auto piece = response.stream()) {
        if (!piece->empty()) {
            out += encode_chunk(*piece);
        }
    }
    out += last_chunk;
    return out;
}

std::string encode_chunk(std::string_view data) {
    return std::format("{:x}\r\n{}\r\n", data.size(), data);
}

} // namespace http
