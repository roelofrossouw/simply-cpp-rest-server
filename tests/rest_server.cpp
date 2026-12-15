#include <sc/rest-server/server.h>
#include <sc_test.h>

#include <nlohmann/json.hpp>

#include <arpa/inet.h>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <netinet/in.h>
#include <stdexcept>
#include <string>
#include <string_view>
#include <sys/socket.h>
#include <mutex>
#include <thread>
#include <unistd.h>

namespace {
    using json = nlohmann::json;

    int available_port() {
        const int socket_fd = socket(AF_INET, SOCK_STREAM, 0);
        if (socket_fd < 0) throw std::runtime_error("Unable to create test socket");

        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        if (bind(socket_fd, reinterpret_cast<const sockaddr *>(&address), sizeof(address)) < 0) {
            close(socket_fd);
            throw std::runtime_error("Unable to reserve test port");
        }

        socklen_t address_size = sizeof(address);
        if (getsockname(socket_fd, reinterpret_cast<sockaddr *>(&address), &address_size) < 0) {
            close(socket_fd);
            throw std::runtime_error("Unable to determine test port");
        }
        close(socket_fd);
        return ntohs(address.sin_port);
    }

    // content_type is sent with a body; "" sends none. headers: more lines, each ending in \r\n.
    std::string request(const int port, const std::string &method, const std::string &path, const std::string &body = {},
                        const std::string &authorization = {}, const std::string &content_type = "application/json",
                        const std::string &headers = {}) {
        for (int attempt = 0; attempt < 100; ++attempt) {
            const int socket_fd = socket(AF_INET, SOCK_STREAM, 0);
            if (socket_fd < 0) throw std::runtime_error("Unable to create test socket");

            sockaddr_in address{};
            address.sin_family = AF_INET;
            address.sin_port = htons(static_cast<std::uint16_t>(port));
            if (inet_pton(AF_INET, "127.0.0.1", &address.sin_addr) != 1) {
                close(socket_fd);
                throw std::runtime_error("Unable to parse test address");
            }

            if (connect(socket_fd, reinterpret_cast<const sockaddr *>(&address), sizeof(address)) == 0) {
                std::string http_request = method + ' ' + path + " HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n";
                if (!authorization.empty()) http_request += "Authorization: " + authorization + "\r\n";
                http_request += headers;
                if (!body.empty()) {
                    if (!content_type.empty()) http_request += "Content-Type: " + content_type + "\r\n";
                    http_request += "Content-Length: " + std::to_string(body.size()) + "\r\n";
                }
                http_request += "\r\n" + body;
                if (send(socket_fd, http_request.data(), http_request.size(), 0) < 0) {
                    close(socket_fd);
                    throw std::runtime_error("Unable to send HTTP request");
                }

                std::string response;
                char buffer[4096];
                for (ssize_t bytes = recv(socket_fd, buffer, sizeof(buffer), 0); bytes > 0;
                     bytes = recv(socket_fd, buffer, sizeof(buffer), 0)) {
                    response.append(buffer, static_cast<std::size_t>(bytes));
                }
                close(socket_fd);
                return response;
            }

            close(socket_fd);
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        throw std::runtime_error("REST server did not start listening");
    }

    // A request sent exactly as given (for framing request() doesn't do, e.g. chunked).
    std::string raw_request(const int port, const std::string &text) {
        const int socket_fd = socket(AF_INET, SOCK_STREAM, 0);
        if (socket_fd < 0) throw std::runtime_error("Unable to create test socket");
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_port = htons(static_cast<std::uint16_t>(port));
        inet_pton(AF_INET, "127.0.0.1", &address.sin_addr);
        if (connect(socket_fd, reinterpret_cast<const sockaddr *>(&address), sizeof(address)) != 0) {
            close(socket_fd);
            throw std::runtime_error("Unable to connect");
        }
        std::size_t sent = 0;
        while (sent < text.size()) {
            const auto bytes = send(socket_fd, text.data() + sent, text.size() - sent, 0);
            if (bytes <= 0) break; // the server may close early; read what it answered
            sent += static_cast<std::size_t>(bytes);
        }
        std::string response;
        char buffer[4096];
        for (ssize_t bytes = recv(socket_fd, buffer, sizeof(buffer), 0); bytes > 0; bytes = recv(socket_fd, buffer, sizeof(buffer), 0)) {
            response.append(buffer, static_cast<std::size_t>(bytes));
        }
        close(socket_fd);
        return response;
    }

    // The response's head (status line and headers), lowercased, with a leading \r\n so a header is found as "\r\nname: value\r\n".
    std::string head_of(const std::string &response) {
        auto head = "\r\n" + response.substr(0, response.find("\r\n\r\n") + 2);
        for (auto &c: head) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        return head;
    }

    // The default headers every answer carries, and no oatpp in it.
    bool has_default_headers(const std::string &response) {
        const auto head = head_of(response);
        const auto once = [&](const std::string &line) {
            const auto first = head.find(line);
            return first != std::string::npos && head.find(line, first + 1) == std::string::npos;
        };
        return once("\r\nserver: ") && once("\r\nstrict-transport-security: ") && once("\r\nx-content-type-options: ") &&
               once("\r\nx-frame-options: ") && once("\r\ncontent-security-policy: ") &&
               head.find("\r\nserver: api\r\n") != std::string::npos &&
               head.find("\r\nstrict-transport-security: max-age=31536000\r\n") != std::string::npos &&
               head.find("\r\nx-content-type-options: nosniff\r\n") != std::string::npos &&
               head.find("\r\nx-frame-options: deny\r\n") != std::string::npos &&
               head.find("\r\ncontent-security-policy: frame-ancestors 'none'\r\n") != std::string::npos &&
               response.find("oatpp") == std::string::npos;
    }

    json response_body(const std::string &response) {
        const auto body_start = response.find("\r\n\r\n");
        if (body_start == std::string::npos) throw std::runtime_error("HTTP response has no body");
        return json::parse(response.substr(body_start + 4));
    }
}

int main() {
    const auto *secret = std::getenv("SC_REST_SERVER_TEST_JWT_SECRET");
    if (!secret || !*secret) {
        std::cerr << "SC_REST_SERVER_TEST_JWT_SECRET is required for the JWT integration test\n";
        return EXIT_FAILURE;
    }

    const int port = available_port();
    sc::rest_server::server server{{"127.0.0.1", port}};
    server.configure_jwt({
        .secret = secret,
        .access_token_lifetime = std::chrono::seconds{300},
        .refresh_token_lifetime = std::chrono::hours{3},
        // Returns an id rather than the login name, which then becomes the tokens' "sub".
        .validate_credentials = [](const std::string_view username, const std::string_view password) {
            return username == "test" && password == "test" ? std::string{"user-42"} : std::string{};
        },
    });
    server.api_info("Test API", "1.2.3", "For the tests");
    server.get("/health", [](const sc::rest_server::request &request) {
        return sc::rest_server::response{200, request.method + " ready"};
    }, "Whether it's up");
    server.bearer_get("/protected", [](const sc::rest_server::request &request) {
        return sc::rest_server::response{200, "protected for " + request.claims.at("sub").get<std::string>() + " (" +
                                      request.claims.at("type").get<std::string>() + ") from " +
                                      request.claims.at("source").get<std::string>()};
    });
    server.get("/csv", [](const sc::rest_server::request &) {
        return sc::rest_server::response{200, "name,kind\nsimply-cpp,library\n", sc::rest_server::content_type::csv};
    });
    server.get("/binary", [](const sc::rest_server::request &) {
        return sc::rest_server::response{200, std::string("a\0b\xff", 4), sc::rest_server::content_type::binary};
    });
    server.get("/custom", [](const sc::rest_server::request &) {
        return sc::rest_server::response{200, "<svg/>", "image/svg+xml"};
    });
    server.get("/address", [](const sc::rest_server::request &request) {
        return sc::rest_server::response{200, request.remote_address};
    });
    server.get("/peer", [](const sc::rest_server::request &request) {
        return sc::rest_server::response{200, request.peer_address};
    });
    // Everything a handler is told about the request, back as JSON.
    const auto inspect = [](const sc::rest_server::request &request) {
        const json seen{{"path", request.path}, {"query_string", request.query_string}, {"query", request.query},
                        {"content_type", request.content_type}, {"json", request.json}, {"body", request.body},
                        {"headers", request.headers}};
        return sc::rest_server::response{200, seen.dump(), sc::rest_server::content_type::json};
    };
    server.get("/inspect", inspect);
    server.post("/inspect", inspect);
    // {name} segments: the route matches any value there, and the handler gets them decoded.
    const auto located = [](const sc::rest_server::request &request) {
        return sc::rest_server::response{200, json{{"parameters", request.parameters}, {"path", request.path}}.dump(), sc::rest_server::content_type::json};
    };
    server.group("Tracking"); // the routes below, until the next group()
    server.get("/tel/location/{lat}/{lng}", located, "A place's name", {
        {.name = "lat", .description = "degrees north", .type = sc::rest_server::parameter_type::number, .example = "-26.96"},
        {.name = "radius", .description = "metres around it", .type = sc::rest_server::parameter_type::integer, .example = "500"},
        {.name = "key", .description = "the caller's key", .required = true}});
    server.get("/tel/gps/{device}", located);
    server.get("/tel/gps", located);
    server.deprecated("GET", "/tel/gps", "GET /gps");
    server.group({}); // back to General
    server.get("/claims", [](const sc::rest_server::request &request) {
        return sc::rest_server::response{200, request.claims.is_null() ? "none" : request.claims.dump()};
    });

    SECTION("Not running before run()");
    CHECK(!server.wait_until_running(std::chrono::milliseconds{50}));

    std::thread server_thread{[&server] { server.run(); }};

    SECTION("wait_until_running() once run() has started");
    CHECK(server.wait_until_running());

    SECTION("Content types");
    CHECK_EQ(sc::rest_server::content_type_header(sc::rest_server::content_type::text), std::string_view{"text/plain; charset=utf-8"});
    CHECK_EQ(sc::rest_server::content_type_header(sc::rest_server::content_type::json), std::string_view{"application/json"});
    CHECK_EQ(sc::rest_server::content_type_header(sc::rest_server::content_type::csv), std::string_view{"text/csv; charset=utf-8"});
    CHECK_EQ(sc::rest_server::content_type_header(sc::rest_server::content_type::binary), std::string_view{"application/octet-stream"});
    CHECK((sc::rest_server::response{}.content_type == sc::rest_server::content_type::text));
    CHECK((sc::rest_server::media_type{sc::rest_server::content_type::json} == "application/json"));
    CHECK_EQ(sc::rest_server::media_type{std::string{"image/png"}}.value(), std::string{"image/png"});
    const std::string as_string = sc::rest_server::media_type{sc::rest_server::content_type::csv};
    CHECK_EQ(as_string, std::string{"text/csv; charset=utf-8"});

    SECTION("Unprotected GET route");
    const auto health_response = request(port, "GET", "/health");
    CHECK(health_response.starts_with("HTTP/1.1 200"));
    CHECK(health_response.ends_with("GET ready"));

    SECTION("The path and the query string");
    {
        const auto plain = response_body(request(port, "GET", "/inspect"));
        CHECK_EQ(plain["path"].get<std::string>(), std::string{"/inspect"});
        CHECK_EQ(plain["query_string"].get<std::string>(), std::string{});
        CHECK(plain["query"].is_object() && plain["query"].empty());

        const auto seen = response_body(request(port, "GET", "/inspect?page=2&tag=a%20b&name=Anna+Marie&flag&d=1&d=2&e[]=3&=x&&q=%3D%26"));
        CHECK_EQ(seen["path"].get<std::string>(), std::string{"/inspect"}); // the route still matched
        CHECK_EQ(seen["query_string"].get<std::string>(), std::string{"page=2&tag=a%20b&name=Anna+Marie&flag&d=1&d=2&e[]=3&=x&&q=%3D%26"});
        const auto &query = seen["query"];
        CHECK_EQ(query["page"].get<std::string>(), std::string{"2"}); // values stay text
        CHECK_EQ(query["tag"].get<std::string>(), std::string{"a b"});
        CHECK_EQ(query["name"].get<std::string>(), std::string{"Anna Marie"});
        CHECK_EQ(query["flag"].get<std::string>(), std::string{});
        CHECK(query["d"] == json({"1", "2"}));
        CHECK(query["e"] == json({"3"}));
        CHECK_EQ(query["q"].get<std::string>(), std::string{"=&"});
        CHECK_EQ(query.size(), std::size_t{7}); // the nameless =x and the empty pair are skipped
    }

    SECTION("Path parameters: {name} segments, decoded; the plain path still its own route");
    {
        const auto place = response_body(request(port, "GET", "/tel/location/-27.960415/28.9749"));
        CHECK_EQ(place["parameters"]["lat"].get<std::string>(), std::string{"-27.960415"});
        CHECK_EQ(place["parameters"]["lng"].get<std::string>(), std::string{"28.9749"});
        CHECK_EQ(place["path"].get<std::string>(), std::string{"/tel/location/-27.960415/28.9749"});
        const auto device = response_body(request(port, "GET", "/tel/gps/a%20b+c?x=1"));
        CHECK_EQ(device["parameters"]["device"].get<std::string>(), std::string{"a b+c"}); // a path keeps its +
        const auto plain = response_body(request(port, "GET", "/tel/gps"));
        CHECK(plain["parameters"].is_object() && plain["parameters"].empty());
        CHECK(request(port, "GET", "/tel/location/1").starts_with("HTTP/1.1 404")); // a segment short
        const auto none = response_body(request(port, "GET", "/inspect"));
        CHECK(!none.contains("parameters") || none["parameters"].empty());
    }

    SECTION("A JSON body as JSON");
    {
        const auto typed = response_body(request(port, "POST", "/inspect?id=7", R"({"name":"Alex","tags":["a","b"]})"));
        CHECK_EQ(typed["content_type"].get<std::string>(), std::string{"application/json"});
        CHECK_EQ(typed["json"]["name"].get<std::string>(), std::string{"Alex"});
        CHECK_EQ(typed["json"]["tags"].size(), std::size_t{2});
        CHECK_EQ(typed["query"]["id"].get<std::string>(), std::string{"7"});

        const auto with_charset = response_body(request(port, "POST", "/inspect", "[1,2]", {}, "application/problem+json; charset=utf-8"));
        CHECK(with_charset["json"] == json({1, 2}));

        const auto untyped = response_body(request(port, "POST", "/inspect", R"(  {"a":1})", {}, ""));
        CHECK_EQ(untyped["content_type"].get<std::string>(), std::string{});
        CHECK_EQ(untyped["json"]["a"].get<int>(), 1); // no Content-Type, but it is JSON

        const auto form = response_body(request(port, "POST", "/inspect", R"({"a":1})", {}, "application/x-www-form-urlencoded"));
        CHECK(form["json"].is_null()); // another type isn't read as JSON
        CHECK_EQ(form["body"].get<std::string>(), std::string{R"({"a":1})"});

        const auto broken = response_body(request(port, "POST", "/inspect", R"({"a":)"));
        CHECK(broken["json"].is_null());
        CHECK_EQ(broken["body"].get<std::string>(), std::string{R"({"a":)"});

        const auto text = response_body(request(port, "POST", "/inspect", "hello", {}, ""));
        CHECK(text["json"].is_null());
    }

    SECTION("Headers by lowercased name, repeats joined; the body kept byte for byte");
    {
        const std::string raw = "{ \"event\" :\t\"gps\",\r\n  \"n\":1.50 }  \n";
        const auto seen = response_body(request(port, "POST", "/inspect", raw, "Bearer abc", "application/json",
                                                "X-Example-Signature: sha256=00ff\r\nX-Example-Event: gps\r\n"
                                                "X-Tag: a\r\nx-tag: b\r\n"));
        CHECK_EQ(seen["body"].get<std::string>(), raw);
        const auto &headers = seen["headers"];
        CHECK_EQ(headers["x-example-signature"].get<std::string>(), std::string{"sha256=00ff"});
        CHECK_EQ(headers["x-example-event"].get<std::string>(), std::string{"gps"});
        CHECK(!headers.contains("X-Example-Event"));
        // Both values, in whichever order oatpp keeps them (it differs between macOS and Linux).
        const auto tags = headers["x-tag"].get<std::string>();
        CHECK(tags == "a, b" || tags == "b, a");
        CHECK_EQ(headers["authorization"].get<std::string>(), std::string{"Bearer abc"});
        CHECK_EQ(headers["content-type"].get<std::string>(), std::string{"application/json"});
        CHECK_EQ(headers["content-length"].get<std::string>(), std::to_string(raw.size()));
        CHECK_EQ(headers["host"].get<std::string>(), std::string{"localhost"});
    }

    SECTION("A chunked body (Transfer-Encoding: chunked, no Content-Length), as a proxy sends a large one");
    {
        // About 1 MB in 4 KB chunks: Apache's mod_proxy streams a body over 16 KB chunked.
        std::string raw;
        while (raw.size() < 1024 * 1024) raw += "{\"id\":" + std::to_string(raw.size()) + ",\"text\":\"0123456789abcdef\"},";
        std::string chunked;
        for (std::size_t at = 0; at < raw.size(); at += 4096) {
            const auto piece = raw.substr(at, 4096);
            char size[16];
            std::snprintf(size, sizeof size, "%zx", piece.size());
            chunked += std::string{size} + "\r\n" + piece + "\r\n";
        }
        chunked += "0\r\n\r\n";
        const auto response = raw_request(port, "POST /inspect HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n"
                                                "Content-Type: text/plain\r\nTransfer-Encoding: chunked\r\n\r\n" + chunked);
        CHECK(response.starts_with("HTTP/1.1 200"));
        const auto seen = response_body(response);
        CHECK_EQ(seen["body"].get<std::string>().size(), raw.size());
        CHECK(seen["body"].get<std::string>() == raw);
    }

    SECTION("JWT token creation");
    const auto invalid_token_response = request(port, "POST", "/create_token", R"({"username":"test","password":"wrong"})");
    CHECK(invalid_token_response.starts_with("HTTP/1.1 401"));

    const auto token_response = request(port, "POST", "/create_token", R"({"username":"test","password":"test"})");
    CHECK(token_response.starts_with("HTTP/1.1 200"));
    const auto tokens = response_body(token_response);
    CHECK_EQ(tokens.at("token_type"), "Bearer");
    CHECK_EQ(tokens.at("expires_in"), 300);
    CHECK_EQ(tokens.at("refresh_expires_in"), 10800);

    SECTION("Bearer protected route");
    const auto unauthorized_response = request(port, "GET", "/protected");
    CHECK(unauthorized_response.starts_with("HTTP/1.1 401"));
    const auto protected_response = request(port, "GET", "/protected", {}, "Bearer " + tokens.at("access_token").get<std::string>());
    CHECK(protected_response.starts_with("HTTP/1.1 200"));
    CHECK(protected_response.ends_with("protected for user-42 (access) from 127.0.0.1"));

    SECTION("Responses carry their content type");
    const auto csv_response = request(port, "GET", "/csv");
    CHECK(csv_response.find("Content-Type: text/csv; charset=utf-8\r\n") != std::string::npos);
    CHECK(csv_response.ends_with("name,kind\nsimply-cpp,library\n"));
    const auto binary_response = request(port, "GET", "/binary");
    CHECK(binary_response.find("Content-Type: application/octet-stream\r\n") != std::string::npos);
    CHECK(binary_response.ends_with(std::string("\r\n\r\na\0b\xff", 8))); // zero byte kept
    const auto custom_response = request(port, "GET", "/custom");
    CHECK(custom_response.find("Content-Type: image/svg+xml\r\n") != std::string::npos);
    CHECK(request(port, "GET", "/health").find("Content-Type: text/plain; charset=utf-8\r\n") != std::string::npos);

    SECTION("Requests carry the client's address");
    CHECK(request(port, "GET", "/address").ends_with("\r\n\r\n127.0.0.1"));

    SECTION("Behind a trusted proxy (loopback by default): the client from X-Forwarded-For");
    {
        const auto through = [&](const std::string &forwarded) {
            const auto answer = request(port, "GET", "/address", {}, {}, "application/json", "X-Forwarded-For: " + forwarded + "\r\n");
            return answer.substr(answer.find("\r\n\r\n") + 4);
        };
        CHECK_EQ(through("203.0.113.7"), std::string{"203.0.113.7"});
        CHECK_EQ(through("198.51.100.1, 203.0.113.7"), std::string{"203.0.113.7"}); // the nearest: what the proxy saw
        CHECK_EQ(through("203.0.113.7, 127.0.0.1"), std::string{"203.0.113.7"});    // a trusted proxy in between
        CHECK_EQ(through(" "), std::string{"127.0.0.1"});                           // nothing in it
        const auto peer = request(port, "GET", "/peer", {}, {}, "application/json", "X-Forwarded-For: 203.0.113.7\r\n");
        CHECK(peer.ends_with("\r\n\r\n127.0.0.1")); // the connection's own
        server.reset_usage();
        (void) through("203.0.113.9");
        CHECK(server.usage_metrics().find("sc_rest_client_requests_total{client=\"203.0.113.9\"} 1") != std::string::npos);
    }

    SECTION("Unprotected routes have no claims");
    CHECK(request(port, "GET", "/claims").ends_with("none"));
    CHECK(request(port, "GET", "/claims", {}, "Bearer " + tokens.at("access_token").get<std::string>()).ends_with("none"));

    SECTION("JWT token refresh");
    const auto refresh_response = request(
        port, "POST", "/refresh_token", json{{"refresh_token", tokens.at("refresh_token")}}.dump());
    CHECK(refresh_response.starts_with("HTTP/1.1 200"));
    const auto refreshed_tokens = response_body(refresh_response);
    CHECK_EQ(refreshed_tokens.at("expires_in"), 300);
    CHECK(refreshed_tokens.at("refresh_expires_in").get<int>() > 0);
    CHECK(refreshed_tokens.at("refresh_expires_in").get<int>() <= 10800);

    SECTION("A refreshed access token has the claims too");
    const auto refreshed_protected = request(port, "GET", "/protected", {},
                                             "Bearer " + refreshed_tokens.at("access_token").get<std::string>());
    CHECK(refreshed_protected.ends_with("protected for user-42 (access) from 127.0.0.1"));

    SECTION("The documentation: the list at /, OpenAPI, Swagger UI");
    {
        const auto list = request(port, "GET", "/");
        CHECK(list.starts_with("HTTP/1.1 200"));
        const auto text = list.substr(list.find("\r\n\r\n") + 4);
        CHECK(text.starts_with("Test API 1.2.3\nFor the tests\n"));
        CHECK(text.find("GET  /health") != std::string::npos);
        CHECK(text.find("Whether it's up") != std::string::npos);
        CHECK(text.find("GET  /protected") != std::string::npos);
        CHECK(text.find("(needs a bearer token)") != std::string::npos);
        CHECK(text.find("POST /create_token") != std::string::npos);
        CHECK(text.find("GET  /openapi.json") != std::string::npos);

        const auto document = response_body(request(port, "GET", "/openapi.json"));
        CHECK_EQ(document["openapi"].get<std::string>(), std::string{"3.0.3"});
        CHECK_EQ(document["servers"][0]["url"].get<std::string>(), std::string{"."});
        CHECK_EQ(document["info"]["title"].get<std::string>(), std::string{"Test API"});
        CHECK_EQ(document["paths"]["/health"]["get"]["summary"].get<std::string>(), std::string{"Whether it's up"});
        CHECK(document["paths"]["/protected"]["get"].contains("security"));
        CHECK(!document["paths"]["/health"]["get"].contains("security"));
        CHECK(document["paths"]["/create_token"]["post"]["requestBody"]["content"]["application/json"]["schema"]["properties"].contains("password"));
        CHECK_EQ(document["components"]["securitySchemes"]["bearer"]["scheme"].get<std::string>(), std::string{"bearer"});
        const auto &located = document["paths"]["/tel/location/{lat}/{lng}"]["get"]["parameters"];
        CHECK_EQ(located.size(), std::size_t{4}); // the path's two, described or not, then the query's
        CHECK_EQ(located[0]["name"].get<std::string>(), std::string{"lat"});
        CHECK_EQ(located[0]["schema"]["type"].get<std::string>(), std::string{"number"});
        CHECK_EQ(located[0]["description"].get<std::string>(), std::string{"degrees north"});
        CHECK_EQ(located[0]["example"].get<std::string>(), std::string{"-26.96"});
        CHECK_EQ(located[1]["name"].get<std::string>(), std::string{"lng"});
        CHECK_EQ(located[1]["in"].get<std::string>(), std::string{"path"});
        CHECK(!located[1].contains("description"));
        CHECK_EQ(located[2]["name"].get<std::string>(), std::string{"radius"});
        CHECK_EQ(located[2]["in"].get<std::string>(), std::string{"query"});
        CHECK_EQ(located[2]["schema"]["type"].get<std::string>(), std::string{"integer"});
        CHECK(!located[2]["required"].get<bool>());
        CHECK(located[3]["required"].get<bool>());
        CHECK(text.find("?radius=  metres around it") != std::string::npos);  // listed under the route
        CHECK(text.find("?key=  the caller's key (required)") != std::string::npos);
        CHECK(text.find("{lat}  degrees north") != std::string::npos);
        CHECK(!document["paths"]["/tel/gps"]["get"].contains("parameters"));
        CHECK(document["paths"]["/tel/gps"]["get"]["deprecated"].get<bool>());
        // Groups: General first (the library's own routes too), then Tracking, then Deprecated.
        CHECK_EQ(document["tags"].dump(), std::string{R"([{"name":"General"},{"name":"Tracking"},{"name":"Deprecated"}])"});
        CHECK_EQ(document["paths"]["/tel/gps/{device}"]["get"]["tags"][0].get<std::string>(), std::string{"Tracking"});
        CHECK_EQ(document["paths"]["/tel/gps"]["get"]["tags"][0].get<std::string>(), std::string{"Deprecated"}); // deprecated wins
        CHECK_EQ(document["paths"]["/claims"]["get"]["tags"][0].get<std::string>(), std::string{"General"});
        CHECK_EQ(document["paths"]["/create_token"]["post"]["tags"][0].get<std::string>(), std::string{"General"});
        CHECK_EQ(document["paths"]["/docs"]["get"]["tags"][0].get<std::string>(), std::string{"General"});
        const auto general = text.find("\nGeneral\n"), tracking = text.find("\nTracking\n"), deprecated = text.find("\nDeprecated\n");
        CHECK(general != std::string::npos && tracking != std::string::npos && deprecated != std::string::npos);
        CHECK(general < tracking && tracking < deprecated);
        CHECK(text.find("GET  /tel/gps/{device}") > tracking && text.find("GET  /tel/gps/{device}") < deprecated);
        CHECK_EQ(document["paths"]["/tel/gps"]["get"]["description"].get<std::string>(), std::string{"Deprecated: use GET /gps."});
        CHECK(!document["paths"]["/health"]["get"].contains("deprecated"));
        CHECK(text.find("GET  /tel/gps                   (deprecated: use GET /gps)") != std::string::npos ||
              text.find("(deprecated: use GET /gps)") != std::string::npos);
        CHECK_THROWS_AS(server.deprecated("GET", "/nothing"), std::logic_error); // running: too late either way

        const auto page = request(port, "GET", "/docs");
        CHECK(page.starts_with("HTTP/1.1 200"));
        CHECK(page.find("SwaggerUIBundle") != std::string::npos);
        CHECK(page.find("url: \"openapi.json\"") != std::string::npos); // relative: works behind a proxy's path too
        CHECK(request(port, "GET", "/swagger").starts_with("HTTP/1.1 404")); // /docs only
    }

    SECTION("A path that isn't there: 404, with the list");
    {
        const auto missing = request(port, "GET", "/no/such/route");
        CHECK(missing.starts_with("HTTP/1.1 404"));
        CHECK(missing.find("GET  /health") != std::string::npos);
        CHECK(request(port, "POST", "/nothing", "{}").starts_with("HTTP/1.1 404"));
        CHECK(request(port, "GET", "/health").starts_with("HTTP/1.1 200")); // the real routes still win
    }

    SECTION("Usage: by route pattern and status, timed, by client; for Prometheus and as JSON");
    {
        server.reset_usage();
        (void) request(port, "GET", "/tel/gps/1");
        (void) request(port, "GET", "/tel/gps/2");
        (void) request(port, "GET", "/protected");      // 401
        (void) request(port, "GET", "/no/such/thing");  // the catch-all
        const auto metrics = request(port, "GET", "/usage");
        CHECK(metrics.starts_with("HTTP/1.1 200"));
        CHECK(metrics.find("text/plain; version=0.0.4") != std::string::npos);
        const auto text = metrics.substr(metrics.find("\r\n\r\n") + 4);
        const auto has = [&](const std::string &line) {
            const bool found = text.find(line) != std::string::npos;
            CHECK_MSG(found, "no \"" + line + "\" in /usage");
        };
        has("sc_rest_info{title=\"Test API\",version=\"1.2.3\"} 1\n");
        has("sc_rest_requests_total{method=\"GET\",route=\"/tel/gps/{device}\",status=\"200\"} 2\n"); // one pattern, not two paths
        has("sc_rest_requests_total{method=\"GET\",route=\"/protected\",status=\"401\"} 1\n");
        has("sc_rest_requests_total{method=\"GET\",route=\"unmatched\",status=\"404\"} 1\n");
        has("sc_rest_request_duration_seconds_bucket{method=\"GET\",route=\"/tel/gps/{device}\",le=\"+Inf\"} 2\n");
        has("sc_rest_request_duration_seconds_count{method=\"GET\",route=\"/tel/gps/{device}\"} 2\n");
        has("sc_rest_client_requests_total{client=\"127.0.0.1\"} 4\n"); // the /usage asking now isn't counted yet
        has("sc_rest_client_errors_total{client=\"127.0.0.1\"} 2\n");
        has("sc_rest_clients 1\n");
        has("# TYPE sc_rest_request_duration_seconds histogram\n");

        const auto report = response_body(request(port, "GET", "/usage?format=json"));
        CHECK_EQ(report["requests"].get<int>(), 5); // and the /usage above
        CHECK_EQ(report["clients"][0]["address"].get<std::string>(), std::string{"127.0.0.1"});
        CHECK_EQ(report["routes"][0]["route"].get<std::string>(), std::string{"/tel/gps/{device}"}); // the busiest first
        CHECK_EQ(report["routes"][0]["by_status"]["200"].get<int>(), 2);
        CHECK(report["routes"][0]["average_ms"].get<double>() >= 0);
        CHECK_EQ(server.usage()["requests"].get<int>(), 6); // the same, from the program
        CHECK(server.usage_metrics().find("sc_rest_uptime_seconds") != std::string::npos);
        CHECK(request(port, "GET", "/").find("GET  /usage") != std::string::npos); // listed
    }

    SECTION("Every answer carries the security headers, and no oatpp: routes, documentation, 401, 404, oatpp's errors");
    {
        const auto ok = request(port, "GET", "/health");
        CHECK(ok.starts_with("HTTP/1.1 200 OK\r\n"));
        CHECK(has_default_headers(ok));
        CHECK(has_default_headers(request(port, "GET", "/")));
        CHECK(has_default_headers(request(port, "GET", "/docs")));
        CHECK(has_default_headers(request(port, "GET", "/openapi.json")));
        CHECK(has_default_headers(request(port, "GET", "/usage")));
        const auto refused = request(port, "GET", "/protected");
        CHECK(refused.starts_with("HTTP/1.1 401 Unauthorized\r\n"));
        CHECK(has_default_headers(refused));
        const auto missing = request(port, "GET", "/nothing");
        CHECK(missing.starts_with("HTTP/1.1 404 Not Found\r\n"));
        CHECK(has_default_headers(missing));
        // A method no route has: oatpp's own 404, through its error handler (as is the 400 for a request
        // oatpp can't read, which skips the response interceptors: the error handler puts the headers on too)
        const auto unrouted = request(port, "DELETE", "/health");
        CHECK(unrouted.starts_with("HTTP/1.1 404 Not Found\r\n"));
        CHECK(has_default_headers(unrouted));
        CHECK_EQ(response_body(unrouted), (json{{"error", "Not Found"}}));
        CHECK(unrouted.find("/health") == std::string::npos); // the path isn't repeated
        CHECK(request(port, "GET", "/csv").find("Content-Type: text/csv; charset=utf-8\r\n") != std::string::npos); // kept
    }

    server.stop();
    server_thread.join();

    SECTION("oatpp's log level, set while running");
    CHECK_NOTHROW(sc::rest_server::server::log_level(sc::log_level::debug));
    CHECK_NOTHROW(sc::rest_server::server::log_level(sc::log_level::warning));

    SECTION("Not running after stop()");
    CHECK(!server.wait_until_running(std::chrono::milliseconds{0}));

    SECTION("Without documentation: no list, no catch-all");
    {
        const int other_port = available_port();
        sc::rest_server::server plain{{"127.0.0.1", other_port}};
        plain.documentation(false);
        plain.show_usage(false);
        plain.trusted_proxies({}); // no proxies believed
        plain.get("/health", [](const sc::rest_server::request &) { return sc::rest_server::response{200, "up"}; });
        plain.get("/address", [](const sc::rest_server::request &request) { return sc::rest_server::response{200, request.remote_address}; });
        CHECK_THROWS_AS(plain.deprecated("GET", "/nothing"), std::invalid_argument); // no such route
        CHECK_THROWS_AS(plain.deprecated("POST", "/health"), std::invalid_argument); // by method too
        std::thread serving{[&plain] { plain.run(); }};
        CHECK(plain.wait_until_running());
        CHECK(request(other_port, "GET", "/").starts_with("HTTP/1.1 404"));
        CHECK(request(other_port, "GET", "/openapi.json").starts_with("HTTP/1.1 404"));
        CHECK(request(other_port, "GET", "/health").ends_with("up"));
        CHECK(request(other_port, "GET", "/address", {}, {}, "application/json", "X-Forwarded-For: 203.0.113.7\r\n").ends_with("127.0.0.1"));
        CHECK(request(other_port, "GET", "/usage").starts_with("HTTP/1.1 404")); // not served, still kept:
        CHECK(plain.usage_metrics().find("route=\"/health\",status=\"200\"} 1") != std::string::npos);
        CHECK_THROWS_AS(plain.show_usage(true), std::logic_error); // not while running
        plain.stop();
        serving.join();
    }

    SECTION("Response headers changed: HSTS off, another Server, one added, one left out; bad ones refused");
    {
        const int header_port = available_port();
        sc::rest_server::server changed{{"127.0.0.1", header_port}};
        changed.documentation(false);
        changed.strict_transport_security(std::chrono::seconds{0});
        changed.response_header("server", "edge");          // case ignored: replaces Server
        changed.response_header("X-Frame-Options", "");     // left out
        changed.response_header("Referrer-Policy", "no-referrer");
        CHECK_THROWS_AS(changed.response_header("Server", ""), std::invalid_argument);
        CHECK_THROWS_AS(changed.response_header("Bad Name", "x"), std::invalid_argument);
        CHECK_THROWS_AS(changed.response_header("X-Injected", "a\r\nSet-Cookie: b"), std::invalid_argument);
        CHECK_THROWS_AS(changed.response_header("Content-Type", "text/html"), std::invalid_argument);
        CHECK_THROWS_AS(changed.strict_transport_security(std::chrono::seconds{-1}), std::invalid_argument);
        changed.get("/health", [](const sc::rest_server::request &) { return sc::rest_server::response{200, "up"}; });
        std::thread serving{[&changed] { changed.run(); }};
        CHECK(changed.wait_until_running());
        for (const auto &answer: {request(header_port, "GET", "/health"), request(header_port, "GET", "/nothing")}) {
            const auto head = head_of(answer);
            CHECK(head.find("\r\nserver: edge\r\n") != std::string::npos);
            CHECK(head.find("strict-transport-security") == std::string::npos);
            CHECK(head.find("x-frame-options") == std::string::npos);
            CHECK(head.find("\r\nreferrer-policy: no-referrer\r\n") != std::string::npos);
            CHECK(head.find("\r\nx-content-type-options: nosniff\r\n") != std::string::npos);
            CHECK(answer.find("oatpp") == std::string::npos);
        }
        CHECK_THROWS_AS(changed.response_header("X-Late", "1"), std::logic_error); // not while running
        changed.stop();
        serving.join();
    }

    SECTION("A fixed bearer token, and documentation that needs it");
    {
        const int token_port = available_port();
        const std::string token(40, 'k');
        sc::rest_server::server agent{{"127.0.0.1", token_port}};
        agent.api_info("Agent", "1.0", "For the tests");
        CHECK_THROWS_AS(agent.bearer_get("/early", [](const sc::rest_server::request &) { return sc::rest_server::response{}; }), std::logic_error);
        CHECK_THROWS_AS(agent.bearer_token(""), std::invalid_argument);
        agent.bearer_token(token);
        CHECK_THROWS_AS(agent.bearer_token(token), std::logic_error); // once
        CHECK_THROWS_AS(agent.configure_jwt({"secret", std::chrono::minutes{1}, std::chrono::hours{1},
                                             [](std::string_view, std::string_view) { return std::string{"x"}; }}),
                        std::logic_error); // not both
        agent.documentation_needs_token(true);
        agent.get("/health", [](const sc::rest_server::request &) { return sc::rest_server::response{200, "up"}; }, "Whether it's up");
        agent.bearer_get("/containers", [](const sc::rest_server::request &request) {
            return sc::rest_server::response{200, request.claims.value("sub", std::string{})};
        }, "The containers");
        agent.bearer_post("/jobs", [](const sc::rest_server::request &) { return sc::rest_server::response{200, "queued"}; }, "A job");
        std::thread serving{[&agent] { agent.run(); }};
        CHECK(agent.wait_until_running());
        const auto bearer = "Bearer " + token;

        CHECK(request(token_port, "GET", "/containers").starts_with("HTTP/1.1 401"));
        CHECK(request(token_port, "GET", "/containers", {}, "Bearer " + std::string(40, 'x')).starts_with("HTTP/1.1 401"));
        CHECK(request(token_port, "GET", "/containers", {}, "Bearer " + token + "k").starts_with("HTTP/1.1 401"));
        CHECK(request(token_port, "GET", "/containers", {}, bearer).ends_with("token")); // claims {"sub": "token"}

        // Without a valid token: the open routes, and how many more a token shows.
        const auto open_list = request(token_port, "GET", "/");
        CHECK(open_list.find("GET  /health") != std::string::npos);
        CHECK(open_list.find("/containers") == std::string::npos);
        CHECK(open_list.find("/jobs") == std::string::npos);
        CHECK(open_list.find("2 more routes need a bearer token.") != std::string::npos);
        CHECK(request(token_port, "GET", "/", {}, "Bearer wrong").find("/containers") == std::string::npos);
        const auto open_document = response_body(request(token_port, "GET", "/openapi.json"));
        CHECK(!open_document["paths"].contains("/containers"));
        CHECK(open_document["paths"].contains("/health"));
        CHECK(open_document["info"]["description"].get<std::string>().find("For the tests\n\n**2 more routes need a bearer token.**") == 0);
        CHECK(!open_document["components"]["securitySchemes"]["bearer"].contains("bearerFormat")); // not a JWT
        CHECK(request(token_port, "GET", "/nothing").find("/containers") == std::string::npos); // the 404's list too
        CHECK(open_list.find("isn't valid") == std::string::npos); // no token, no warning
        CHECK(!open_document.contains("x-token"));

        // A token that's refused: the open routes, saying so.
        const auto refused_list = request(token_port, "GET", "/", {}, "Bearer wrong");
        CHECK(refused_list.find("The bearer token sent isn't valid, or has expired") != std::string::npos);
        CHECK(refused_list.find("GET  /health") != std::string::npos);
        const auto refused_document = response_body(request(token_port, "GET", "/openapi.json", {}, "Bearer wrong"));
        CHECK_EQ(refused_document.value("x-token", std::string{}), std::string{"refused"});
        CHECK(!refused_document["paths"].contains("/containers"));

        // With it: everything, and no note.
        const auto full_list = request(token_port, "GET", "/", {}, bearer);
        CHECK(full_list.find("GET  /containers") != std::string::npos);
        CHECK(full_list.find("POST /jobs") != std::string::npos);
        CHECK(full_list.find("more routes need") == std::string::npos);
        const auto full_document = response_body(request(token_port, "GET", "/openapi.json", {}, bearer));
        CHECK(full_document["paths"].contains("/containers"));
        CHECK_EQ(full_document["info"]["description"].get<std::string>(), std::string{"For the tests"});
        CHECK(!full_document.contains("x-token"));

        // The page: a box for the token, sent with its requests.
        const auto page = request(token_port, "GET", "/docs");
        CHECK(page.find("id=\"bearer\"") != std::string::npos);
        CHECK(page.find("requestInterceptor") != std::string::npos);
        CHECK(page.find("x-token") != std::string::npos); // it warns about a refused token
        agent.stop();
        serving.join();
    }

    SECTION("wait_until_running() reports a server that cannot bind at once");
    {
        // 192.0.2.1 is a documentation address, never local, so binding to it fails.
        sc::rest_server::server unbindable{{"192.0.2.1", available_port()}};
        unbindable.get("/health", [](const sc::rest_server::request &) { return sc::rest_server::response{}; });
        bool threw = false;
        std::thread failing{[&unbindable, &threw] {
            try {
                unbindable.run();
            } catch (const std::exception &) {
                threw = true;
            }
        }};
        const auto started = std::chrono::steady_clock::now();
        CHECK(!unbindable.wait_until_running());
        CHECK(std::chrono::steady_clock::now() - started < std::chrono::seconds{2});
        failing.join();
        CHECK(threw);
    }

    SECTION("run_retrying(): tries again until it binds, tells about it, and ends at stop()");
    {
        // An address that isn't there: it keeps trying, tells once (then once a minute), stop() ends it.
        sc::rest_server::server unbindable{{"192.0.2.1", available_port()}};
        std::vector<std::string> told;
        std::mutex told_mutex;
        const auto tell = [&](const std::string &what) {
            const std::lock_guard lock{told_mutex};
            told.push_back(what);
        };
        std::thread retrying{[&] { unbindable.run_retrying(std::chrono::milliseconds{50}, tell); }};
        std::this_thread::sleep_for(std::chrono::milliseconds{400});
        CHECK(!unbindable.wait_until_running(std::chrono::milliseconds{0}));
        const auto started = std::chrono::steady_clock::now();
        unbindable.stop();
        retrying.join();
        CHECK(std::chrono::steady_clock::now() - started < std::chrono::seconds{1});
        CHECK_EQ(told.size(), std::size_t{1}); // several failures, told once
        CHECK(told.at(0).find("trying again every 50 ms") != std::string::npos);

        // stop() before it starts: it returns without binding
        const int free_port = available_port();
        sc::rest_server::server early{{"127.0.0.1", free_port}};
        early.stop();
        early.run_retrying(std::chrono::milliseconds{50});
        CHECK(!early.wait_until_running(std::chrono::milliseconds{0}));

        // The port taken: it binds once the other server lets go, and says so
        const int port = available_port();
        sc::rest_server::server holder{{"127.0.0.1", port}};
        holder.get("/who", [](const sc::rest_server::request &) { return sc::rest_server::response{200, "holder"}; });
        std::thread holding{[&holder] { holder.run(); }};
        CHECK(holder.wait_until_running());
        sc::rest_server::server waiting{{"127.0.0.1", port}};
        waiting.get("/who", [](const sc::rest_server::request &) { return sc::rest_server::response{200, "waiting"}; });
        told.clear();
        std::thread second{[&] { waiting.run_retrying(std::chrono::milliseconds{50}, tell); }};
        std::this_thread::sleep_for(std::chrono::milliseconds{300});
        CHECK(request(port, "GET", "/who").ends_with("holder"));
        holder.stop();
        holding.join();
        CHECK(waiting.wait_until_running(std::chrono::seconds{3}));
        CHECK(request(port, "GET", "/who").ends_with("waiting"));
        waiting.stop();
        second.join();
        {
            const std::lock_guard lock{told_mutex};
            CHECK_EQ(told.size(), std::size_t{2});
            if (told.size() == 2) CHECK(told.at(1).starts_with("bound after "));
        }
    }

    TEST_SUMMARY();
}
