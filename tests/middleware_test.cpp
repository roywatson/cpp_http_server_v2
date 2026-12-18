#include "http/middleware.hpp"
#include "http/router.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

using http::CorsOptions;
using http::Method;
using http::Next;
using http::Request;
using http::Response;
using http::Router;
using http::Status;

namespace {

Request make_request(Method method, std::string path,
                     std::vector<std::pair<std::string, std::string>> headers = {}) {
    Request request;
    request.method = method;
    request.target = path;
    request.path = std::move(path);
    for (auto& [name, value] : headers) {
        request.headers.add(std::move(name), std::move(value));
    }
    return request;
}

/// A middleware that records its name on the way in and out, in a header
/// on the way out, so tests can see the order layers ran in.
auto tracer(std::string name, std::vector<std::string>& log) {
    return [name = std::move(name), &log](const Request& request, Next next) {
        log.push_back(name + " in");
        Response response = next(request);
        log.push_back(name + " out");
        response.headers.add("X-Trace", name);
        return response;
    };
}

Router hello_router() {
    Router router;
    router.get("/hello", [](const Request&) { return Response::text(Status::Ok, "hello"); });
    return router;
}

} // namespace

// ---- The chain ----------------------------------------------------------------

TEST_CASE("Middleware runs in the order added, around the handler", "[middleware]") {
    std::vector<std::string> log;
    Router router;
    router.use(tracer("outer", log));
    router.use(tracer("inner", log));
    router.get("/hello", [&log](const Request&) {
        log.emplace_back("handler");
        return Response::text(Status::Ok, "hello");
    });

    const Response response = router.handle(make_request(Method::Get, "/hello"));

    CHECK(response.body == "hello");
    CHECK(log ==
          std::vector<std::string>{"outer in", "inner in", "handler", "inner out", "outer out"});
    // The inner layer adjusted the response first.
    std::vector<std::string> trace;
    for (const auto& field : response.headers) {
        if (field.name == "X-Trace") {
            trace.push_back(field.value);
        }
    }
    CHECK(trace == std::vector<std::string>{"inner", "outer"});
}

TEST_CASE("Middleware wraps routing failures too", "[middleware]") {
    std::vector<std::string> log;
    Router router = hello_router();
    router.use(tracer("layer", log));

    CHECK(router.handle(make_request(Method::Get, "/missing")).headers.get("X-Trace") == "layer");
    CHECK(router.handle(make_request(Method::Delete, "/hello")).headers.get("X-Trace") == "layer");
    CHECK(log.size() == 4);
}

TEST_CASE("Middleware can answer without calling next", "[middleware]") {
    bool handler_called = false;
    Router router;
    router.use([](const Request& request, Next next) {
        if (!request.headers.contains("Authorization")) {
            return Response::error(Status::Unauthorized);
        }
        return next(request);
    });
    router.get("/secret", [&](const Request&) {
        handler_called = true;
        return Response::text(Status::Ok, "secret");
    });

    CHECK(router.handle(make_request(Method::Get, "/secret")).status == Status::Unauthorized);
    CHECK_FALSE(handler_called);
    CHECK(
        router.handle(make_request(Method::Get, "/secret", {{"Authorization", "Bearer x"}})).body ==
        "secret");
    CHECK(handler_called);
}

TEST_CASE("Middleware can pass on a modified request", "[middleware]") {
    Router router;
    // Serves /v1/... from the routes for /...
    router.use([](const Request& request, Next next) {
        if (!request.path.starts_with("/v1/")) {
            return next(request);
        }
        Request rewritten = request;
        rewritten.path.erase(0, 3);
        return next(rewritten);
    });
    router.get("/items", [](const Request&) { return Response::text(Status::Ok, "items"); });

    CHECK(router.handle(make_request(Method::Get, "/v1/items")).body == "items");
    CHECK(router.handle(make_request(Method::Get, "/items")).body == "items");
}

TEST_CASE("Middleware sees a handler's exception as a 500", "[middleware]") {
    std::vector<std::string> log;
    Router router;
    router.use(tracer("layer", log));
    router.get("/boom", [](const Request&) -> Response { throw std::runtime_error("boom"); });

    const Response response = router.handle(make_request(Method::Get, "/boom"));
    CHECK(response.status == Status::InternalServerError);
    CHECK(response.headers.get("X-Trace") == "layer"); // The layer still ran its second half.
}

TEST_CASE("An exception from middleware becomes a 500 at that layer", "[middleware]") {
    std::vector<std::string> log;
    Router router = hello_router();
    router.use(tracer("outer", log));
    router.use([](const Request&, Next) -> Response { throw std::runtime_error("broken"); });

    const Response response = router.handle(make_request(Method::Get, "/hello"));
    CHECK(response.status == Status::InternalServerError);
    CHECK(response.headers.get("X-Trace") == "outer");
}

TEST_CASE("Next can be called more than once", "[middleware]") {
    int calls = 0;
    Router router;
    // Retries once on a 503.
    router.use([](const Request& request, Next next) {
        Response response = next(request);
        return response.status == Status::ServiceUnavailable ? next(request) : response;
    });
    router.get("/flaky", [&calls](const Request&) {
        return ++calls == 1 ? Response::error(Status::ServiceUnavailable)
                            : Response::text(Status::Ok, "ok");
    });

    CHECK(router.handle(make_request(Method::Get, "/flaky")).status == Status::Ok);
    CHECK(calls == 2);
}

// ---- server_timing ------------------------------------------------------------

TEST_CASE("server_timing reports the time spent in the rest of the chain", "[middleware]") {
    Router router = hello_router();
    router.use(http::server_timing());

    const Response response = router.handle(make_request(Method::Get, "/hello"));
    CHECK(response.body == "hello");
    CHECK_THAT(std::string{response.headers.get("Server-Timing").value_or("")},
               Catch::Matchers::Matches(R"(app;dur=\d+\.\d{3})"));
}

TEST_CASE("server_timing keeps the handler's own metrics", "[middleware]") {
    Router router;
    router.use(http::server_timing());
    router.get("/db", [](const Request&) {
        Response response = Response::text(Status::Ok, "rows");
        response.headers.add("Server-Timing", "db;dur=12");
        return response;
    });

    CHECK(router.handle(make_request(Method::Get, "/db")).headers.count("Server-Timing") == 2);
}

// ---- cors ---------------------------------------------------------------------

namespace {

constexpr std::string_view site = "https://app.example";

Router cors_router(CorsOptions options) {
    Router router = hello_router();
    router.use(http::cors(std::move(options)));
    return router;
}

Request preflight(std::string origin, std::string method = "PUT") {
    return make_request(Method::Options, "/hello",
                        {{"Origin", std::move(origin)},
                         {"Access-Control-Request-Method", std::move(method)},
                         {"Access-Control-Request-Headers", "content-type"}});
}

} // namespace

TEST_CASE("cors allows a listed origin to read responses", "[middleware][cors]") {
    const Router router = cors_router({.allowed_origins = {std::string{site}}});

    const Response response =
        router.handle(make_request(Method::Get, "/hello", {{"Origin", std::string{site}}}));
    CHECK(response.body == "hello");
    CHECK(response.headers.get("Access-Control-Allow-Origin") == site);
    CHECK(response.headers.get("Vary") == "Origin");
    CHECK_FALSE(response.headers.contains("Access-Control-Allow-Credentials"));
}

TEST_CASE("cors leaves other origins and same-origin requests alone", "[middleware][cors]") {
    const Router router = cors_router({.allowed_origins = {std::string{site}}});

    for (const auto& request :
         {make_request(Method::Get, "/hello", {{"Origin", "https://evil.example"}}),
          make_request(Method::Get, "/hello")}) {
        const Response response = router.handle(request);
        CHECK(response.body == "hello");
        CHECK_FALSE(response.headers.contains("Access-Control-Allow-Origin"));
        // The response still depends on the Origin, so caches must know.
        CHECK(response.headers.get("Vary") == "Origin");
    }
}

TEST_CASE("cors answers a preflight request itself", "[middleware][cors]") {
    const Router router = cors_router({
        .allowed_origins = {std::string{site}},
        .allowed_methods = {Method::Get, Method::Put, Method::Delete},
        .allowed_headers = {"Content-Type", "Authorization"},
        .max_age = std::chrono::hours{1},
    });

    // There is no OPTIONS route; without the middleware this would be a 405.
    const Response response = router.handle(preflight(std::string{site}));
    CHECK(response.status == Status::NoContent);
    CHECK(response.headers.get("Access-Control-Allow-Origin") == site);
    CHECK(response.headers.get("Access-Control-Allow-Methods") == "GET, PUT, DELETE");
    CHECK(response.headers.get("Access-Control-Allow-Headers") == "Content-Type, Authorization");
    CHECK(response.headers.get("Access-Control-Max-Age") == "3600");
    CHECK(response.headers.get("Vary") ==
          "Origin, Access-Control-Request-Method, Access-Control-Request-Headers");
}

TEST_CASE("cors passes preflights from other origins to the routes", "[middleware][cors]") {
    const Router router = cors_router({.allowed_origins = {std::string{site}}});

    const Response response = router.handle(preflight("https://evil.example"));
    CHECK(response.status == Status::MethodNotAllowed);
    CHECK_FALSE(response.headers.contains("Access-Control-Allow-Origin"));
}

TEST_CASE("cors treats a plain OPTIONS request as an ordinary request", "[middleware][cors]") {
    const Router router = cors_router({.allowed_origins = {std::string{site}}});

    const Response response =
        router.handle(make_request(Method::Options, "/hello", {{"Origin", std::string{site}}}));
    CHECK(response.status == Status::MethodNotAllowed);
    CHECK(response.headers.get("Access-Control-Allow-Origin") == site);
}

TEST_CASE("cors with \"*\" allows any origin", "[middleware][cors]") {
    const Router router = cors_router({.allowed_origins = {"*"}});

    const Response response =
        router.handle(make_request(Method::Get, "/hello", {{"Origin", "https://anyone.example"}}));
    CHECK(response.headers.get("Access-Control-Allow-Origin") == "*");
    CHECK_FALSE(response.headers.contains("Vary")); // The same for every origin.
}

TEST_CASE("cors names the origin when credentials are allowed", "[middleware][cors]") {
    // Browsers refuse "*" for requests with credentials.
    const Router router =
        cors_router({.allowed_origins = {std::string{site}}, .allow_credentials = true});

    const Response response =
        router.handle(make_request(Method::Get, "/hello", {{"Origin", std::string{site}}}));
    CHECK(response.headers.get("Access-Control-Allow-Origin") == site);
    CHECK(response.headers.get("Access-Control-Allow-Credentials") == "true");
    CHECK(response.headers.get("Vary") == "Origin");
}

TEST_CASE("cors refuses credentials for any origin", "[middleware][cors]") {
    // Otherwise every website could read responses made with the user's
    // cookies.
    CHECK_THROWS_AS(http::cors({.allowed_origins = {"*"}, .allow_credentials = true}),
                    std::invalid_argument);
    CHECK_THROWS_AS(
        http::cors({.allowed_origins = {std::string{site}, "*"}, .allow_credentials = true}),
        std::invalid_argument);
}

TEST_CASE("cors exposes the listed response headers", "[middleware][cors]") {
    const Router router =
        cors_router({.allowed_origins = {std::string{site}}, .exposed_headers = {"ETag"}});

    const Response response =
        router.handle(make_request(Method::Get, "/hello", {{"Origin", std::string{site}}}));
    CHECK(response.headers.get("Access-Control-Expose-Headers") == "ETag");
}

TEST_CASE("cors adds to an existing Vary header without repeating", "[middleware][cors]") {
    Router router;
    router.use(http::cors({.allowed_origins = {std::string{site}}}));
    router.get("/hello", [](const Request&) {
        Response response = Response::text(Status::Ok, "hello");
        response.headers.set("Vary", "Accept-Encoding");
        return response;
    });
    router.get("/varies", [](const Request&) {
        Response response = Response::text(Status::Ok, "hello");
        response.headers.set("Vary", "accept-encoding, origin");
        return response;
    });

    const auto origin = std::pair{std::string{"Origin"}, std::string{site}};
    CHECK(router.handle(make_request(Method::Get, "/hello", {origin})).headers.get("Vary") ==
          "Accept-Encoding, Origin");
    CHECK(router.handle(make_request(Method::Get, "/varies", {origin})).headers.get("Vary") ==
          "accept-encoding, origin");
}

TEST_CASE("cors refuses invalid header names", "[middleware][cors]") {
    CHECK_THROWS_AS(http::cors({.allowed_origins = {"*"}, .allowed_headers = {"Bad Name"}}),
                    std::invalid_argument);
    CHECK_THROWS_AS(http::cors({.allowed_origins = {"*"}, .exposed_headers = {"x\r\ny"}}),
                    std::invalid_argument);
}
