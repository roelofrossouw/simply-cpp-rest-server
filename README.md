# simply-cpp-rest-server

`sc-rest-server` provides a small REST server wrapper built on
[oatpp](https://oatpp.io/). It exposes simple GET and POST route registration,
request bodies, status codes, and response content types without exposing oatpp
types in its public API.

**Documentation:** the [simply-cpp wiki](https://github.com/roelofrossouw/simply-cpp/wiki) has a [REST server guide](https://github.com/roelofrossouw/simply-cpp/wiki/REST-Server) and the [sc-rest-server reference](https://github.com/roelofrossouw/simply-cpp/wiki/Reference-sc-rest-server), plus [getting started](https://github.com/roelofrossouw/simply-cpp/wiki/Getting-Started) for the whole suite.

```cpp
#include <sc/rest-server/server.h>

sc::rest_server::response health(const sc::rest_server::request &) {
    return {200, "ready"};
}

sc::rest_server::response echo(const sc::rest_server::request &request) {
    return {201, request.body, sc::rest_server::content_type::json};
}

int main() {
    sc::rest_server::server server{{"127.0.0.1", 8080}};
    server.get("/health", health);
    server.post("/echo", echo);
    server.run();
}
```

A handler gets the request as a `sc::rest_server::request`: `method`, `path` (without
the query string), `body`, `authorization`, `remote_address` and `content_type`,
plus three parsed forms:

- `parameters`: the values of the route's `{name}` segments, `%XX` decoded
  (since 1.3.0). A route `"/orders/{order}"` matches `/orders/100002623`
  and gets `{"order": "100002623"}`; each `{name}` takes one whole segment,
  and routes are tried in the order they were added. The OpenAPI document lists
  them as path parameters.
- `query`: the query string as a JSON object of decoded strings; a name given
  more than once, or ending in `[]`, is a list. `query_string` keeps the raw text.
- `json`: the body as JSON, when the `Content-Type` is JSON (`application/json`
  or `...+json`), or when there is none and the body is a JSON object or array.
  It is `null` otherwise, or when the body doesn't parse.

`headers` holds every request header by its lowercased name
(`request.headers.at("x-example-signature")`); a header sent more than once has its
values joined with `", "` (in no set order). `body` is the raw body, byte for byte, so a signed
webhook can be checked against it.

```cpp
// POST /orders?dry_run=1  {"item": "book", "count": 2}
sc::rest_server::response order(const sc::rest_server::request &request) {
    const bool dry_run = request.query.value("dry_run", "0") == "1";
    if (!request.json.is_object()) return {400, R"({"error":"JSON object expected"})", sc::rest_server::content_type::json};
    const auto item = request.json.value("item", "");
    const int count = request.json.value("count", 1);
    // ...
    return {dry_run ? 200 : 201, R"({"ok":true})", sc::rest_server::content_type::json};
}

server.post("/orders", order);

// GET /tel/location/-27.96/28.97
server.get("/tel/location/{lat}/{lng}", [](const sc::rest_server::request &request) {
    const auto lat = std::stod(request.parameters["lat"].get<std::string>());
    // ...
    return sc::rest_server::response{200, R"({"ok":true})", sc::rest_server::content_type::json};
});
```

A response's content type is `text` (`text/plain; charset=utf-8`) unless the
handler says otherwise, with a `sc::rest_server::content_type` or any `Content-Type` value as a
string. The body is bytes, so a binary body may contain zero bytes:

```cpp
sc::rest_server::response report(const sc::rest_server::request &) {
    return {200, "name,kind\nsimply-cpp,library\n", sc::rest_server::content_type::csv};
}

sc::rest_server::response logo(const sc::rest_server::request &) {
    static const auto svg = sc::file_get_contents("logo.svg"); // read once
    return {200, svg, "image/svg+xml"};
}

server.get("/report.csv", report);
server.get("/logo.svg", logo);
```

| `sc::rest_server::content_type` | `Content-Type` |
|---|---|
| `text` (default) | `text/plain; charset=utf-8` |
| `json` | `application/json` |
| `csv` | `text/csv; charset=utf-8` |
| `binary` | `application/octet-stream` |

`sc::rest_server::content_type_header(type)` gives the header value, and
`sc::rest_server::content_type_headers` holds them all, in the enum's order.

Call `stop()` from another thread to end `run()`. When `run()` is on a
background thread, `wait_until_running(timeout)` waits until it has bound the
endpoint (returning `true`), or returns `false` as soon as `run()` fails or ends,
or after the timeout (default 5 seconds). Routes must be registered
before the server starts. Oatpp is supplied by the `sc-oatpp` package; its
OpenAPI extension is intentionally not part of this initial API.

A service that binds a particular address (its private address on a container, say) can use
`run_retrying(retry, on_failure)` instead (since 3.1.0): when binding fails, because the address
isn't there yet (a container's DHCP address comes after `network-online.target`: "Cannot assign
requested address") or the port is still taken, it tries again every `retry` (2 s by default) until
it binds, then serves as `run()` does. `on_failure` hears the first failure, then at most one a
minute, and "bound after N failures" once it binds. `stop()` ends it, before or after binding.

## Demo

`sc-rest-server-demo` runs a server and its client in one program: the server in
a background thread, and the main thread calling it with `sc::http::client` - a GET, a
JSON POST, and a route protected with JWT bearer authentication, first without a
token and then with one from `POST /create_token`. Each request is shown with the
response it got. It is installed with the runtime package
(`simply-cpp-rest-server`) and needs no other server. It is a demonstration, not
a test, so CTest doesn't run it:

```bash
sc-rest-server-demo                                          # 127.0.0.1:18080
SC_REST_SERVER_DEMO_SERVER=127.0.0.1:9090 sc-rest-server-demo
```

`SC_REST_SERVER_DEMO_SERVER` is the IPv4 `host[:port]` to listen on and query.
Unset or empty means `127.0.0.1:18080`; an invalid value is an error.

Its source is `examples/sc-rest-server-demo.cpp`; the code below is copied from
it at configure time, so it always matches code that compiles:

<!-- sc-example: examples/sc-rest-server-demo.cpp -->
```cpp
namespace {
    // GET /hello: plain text.
    sc::rest_server::response hello(const sc::rest_server::request &) {
        return {200, "Hello World!"};
    }

    // POST /echo: the request back as JSON. request.query is the query string as JSON, and
    // request.json a JSON body as JSON.
    sc::rest_server::response echo(const sc::rest_server::request &request) {
        const nlohmann::json response{
            {"Path", request.path},
            {"Query", request.query},
            {"Post", request.json}
        };
        return {200, response.dump(2), sc::rest_server::content_type::json};
    }

    // POST /create_token's check: the "sub" for the tokens (a user id, say), or "" to refuse the
    // login. Check your user store here.
    std::string login(const std::string_view username, const std::string_view password) {
        return username == password ? std::string{"102034"} : std::string{};
    }

    // GET /account, with a bearer token. request.claims is the verified token's payload: "sub"
    // is who logged in, "source" the IP address the token was issued to, "exp" when it expires
    // (Unix time).
    sc::rest_server::response account(const sc::rest_server::request &request) {
        const auto expires = sc::datetime::from_unix(request.claims.at("exp").get<long long>());
        const nlohmann::json details{
            {"account", request.claims.at("sub")},
            {"source", request.claims.at("source")},
            {"expires", expires.format("%Y-%m-%d %H:%M:%S %Z")}
        };
        return {200, details.dump(), sc::rest_server::content_type::json};
    }

    // Every route, and the JWT bearer authentication, on the server (before it runs).
    void register_routes(sc::rest_server::server &server) {
        // A description each, for the documentation the server makes of its routes (GET /,
        // /openapi.json, /docs).
        server.api_info("sc-rest-server demo", "1", "A server and its client in one program");
        server.get("/hello", hello, "A greeting, as plain text");
        server.post("/echo", echo, "The request back as JSON: its query and its JSON body");

        // JWT adds POST /create_token and /refresh_token; bearer_ routes then need a token.
        server.configure_jwt({.secret = random_secret(), .validate_credentials = login});
        server.bearer_get("/account", account, "Who the token is for");
    }

    // Serves until stop(). run() blocks, so this runs on a thread of its own.
    void serve(sc::rest_server::server &server) {
        try {
            server.run();
        } catch (const std::exception &error) {
            std::cerr << "sc-rest-server-demo: " << error.what() << '\n';
        }
    }
}

int main() {
    try {
        const auto endpoint = sc::ip_endpoint::parse(sc::getenv("SC_REST_SERVER_DEMO_SERVER", "127.0.0.1"), 18080);
        const auto base_url = "http://" + endpoint.to_string();
        sc::console::title("simply-cpp rest-server: a server and its client in one program");
        sc::console::output() << "The server listens on " << base_url << "  (SC_REST_SERVER_DEMO_SERVER)\n";

        sc::timer sw;
        sc::rest_server::server server{endpoint};
        register_routes(server);

        std::thread server_thread{serve, std::ref(server)};
        const server_thread_guard guard{server, server_thread};
        if (!server.wait_until_running()) throw std::runtime_error{"server did not start on " + base_url};

        sc::console::heading("What the server has: its routes, made from them");
        sc::http::client routes{base_url + "/"};
        sc::console::show_text("GET /", routes.get());

        sc::console::heading("Plain text");
        sc::http::client hello{base_url + "/hello"};
        sc::console::show_text("GET /hello", hello.get());

        sc::console::heading("JSON in, JSON out");
        sc::http::client echo{base_url + "/echo?one=abc&two=5"};
        sc::console::show_text(R"(POST /echo?one=abc&two=5  {"name":"simply-cpp"})", echo.post(R"({"name":"simply-cpp"})"));

        sc::console::heading("A route protected with a JWT bearer token");
        sc::console::subheading("Without a token");
        sc::http::client account{base_url + "/account"};
        sc::console::show_text("GET /account", account.get());

        sc::console::subheading("Logging in with the wrong password");
        sc::http::client login{base_url + "/create_token"};
        sc::console::show_text(R"(POST /create_token  {"username":"demo","password":"wrong"})",
                               login.post(R"({"username":"demo","password":"wrong"})"));

        sc::console::subheading("Logging in");
        const auto tokens = nlohmann::json::parse(login.post(R"({"username":"demo","password":"demo"})"));
        sc::console::show_text(R"(POST /create_token  {"username":"demo","password":"demo"})", tokens.dump(2));

        sc::console::subheading("With the access token");
        account.bearer(tokens.at("access_token").get<std::string>());
        sc::console::show_text("GET /account  (Authorization: Bearer <access_token>)", account.get());
```
<!-- /sc-example -->

## Documentation of the API

The server documents its own routes, from what was registered, at three routes of its own:

| Route | |
|---|---|
| `GET /` | A plain list: each route's method, path, description and whether it needs a bearer token. `curl -s http://host:port` shows it. |
| `GET /openapi.json` | The same as an OpenAPI 3.0 document (bearer routes marked, `/create_token`'s body described), for Swagger UI, Postman and the like. |
| `GET /docs` | Swagger UI on that document: open `http://host:port/docs` in a browser (the page loads Swagger UI from a CDN, so the browser needs internet). |

Any other path answers **404** with the same list, so a mistyped path shows the right ones.
Give each route a description, and the API a title, version and description:

```cpp
server.api_info("OneAPI", ONEAPI_VERSION, "Logins and tracking");
server.get("/hello", hello, "A greeting, as plain text");
server.bearer_get("/account", account, "Who the token is for");
```

```text
OneAPI 1.0.26
Logins and tracking

GET  /               This list of the API's routes
GET  /account        Who the token is for (needs a bearer token)
POST /create_token   A login: an access token (and a refresh token) for the routes that need one
GET  /docs           Swagger UI on /openapi.json
GET  /hello          A greeting, as plain text
...
```

Routes can document their parameters too (since 1.4.0), as a last argument: a
name like one of the path's `{segments}` describes that path parameter, any other
a query parameter. Swagger UI then shows a field for each, filled with the
example:

```cpp
server.get("/orders/{order}/events", events, "An order's events, newest first", {
    {.name = "order", .description = "the order number", .example = "100002955"},
    {.name = "before", .description = "up to this time (default now)", .example = "202610011500"},
    {.name = "limit", .description = "how many (10; at most 1000)", .type = sc::rest_server::parameter_type::integer, .example = "10"},
});
```

The list at `/` shows them under the route (`?limit=  how many ...`). The
documentation only describes them: the handler still reads `request.query` and
`request.parameters`, and checks what it gets.

Routes can be grouped: `server.group("Tracking")` puts the routes added after it
in that group, until the next `group()`. Swagger UI shows each group as a
section, and the list at `/` gives each a heading. Routes without a group, the
library's own among them (`/`, `/docs`, the logins, `/usage`), are "General" and
come first; then the groups in the order they're first used; deprecated routes
come last, as "Deprecated".

```cpp
server.bearer_get("/account", account, "Who the token is for");
server.group("Tracking");
server.bearer_get("/gps/{device}", gps, "A device's live position");
```

A route on its way out can be marked deprecated (since 1.4.0), once added: it
keeps working, Swagger UI shows it struck through, and the list at `/` says what
to use instead. `/usage` counts each route, so it shows when the old one is no
longer used:

```cpp
server.get("/tel/gps/{device}", gps);
server.deprecated("GET", "/tel/gps/{device}", "GET /gps/{device}");
```

A route of the program's own at `/`, `/openapi.json` or `/docs` is kept instead of the
documentation's; `server.documentation(false)` (before `run()`) leaves all of it out, the 404s
then plain. `server.documentation_needs_token(true)` lists the bearer routes only for a request with
a valid token: without one, the list and the OpenAPI document say how many more a token shows, and
`/docs` has a box for it (since 1.8.0).

The documentation works behind a proxy that puts the server under a path
(`https://api.example.com/man/docs`): the page loads `openapi.json` relative to itself, and the
document's server is `.`, so "Try it out" goes to the same place (since 1.7.2).

## Usage figures

The server counts its requests from the start (since 1.3.0) and serves the
figures at `GET /usage`, in Prometheus' text format, or as JSON with
`?format=json`:

| Metric | |
|---|---|
| `sc_rest_requests_total{method, route, status}` | requests answered; `route` is the registered pattern (`/orders/{order}`), `unmatched` for a path no route has |
| `sc_rest_request_duration_seconds{method, route}` | a histogram of how long they took (1 ms to 10 s), so Grafana can show a p95 |
| `sc_rest_response_bytes_total{method, route}` | the response bytes sent |
| `sc_rest_client_requests_total{client}`, `sc_rest_client_errors_total{client}` | requests, and those answered 4xx or 5xx, by client address: the first 1000 addresses, the rest as `other` |
| `sc_rest_clients`, `sc_rest_requests_in_flight`, `sc_rest_uptime_seconds` | addresses seen, requests being answered, seconds counted |
| `sc_rest_info{title, version}` | the `api_info()` title and version, always 1 |

Scrape it with a Prometheus job of `metrics_path: /usage`. `server.show_usage(false)`
(before `run()`) leaves the route out, as does a `/usage` route of the program's
own; the figures are still kept, for `server.usage()` (JSON) and
`server.usage_metrics()` (Prometheus' text), say to add them to a program's own
metrics. `server.reset_usage()` sets them back to zero. Requests are counted when
answered, so a request to `/usage` shows in the next one. Without the
documentation (`documentation(false)`) there is no catch-all, so paths no route
has get oatpp's plain 404 and aren't counted.

## Behind a proxy

A proxy in front of the server (Apache or nginx for TLS, say) makes every
request come from its address. Since 1.5.0 the server believes the
`X-Forwarded-For` header of the proxies it trusts, by default the local
machine's (`127.0.0.1`, `::1`): `request.remote_address`, the usage figures'
clients and a token's `source` are then the client the proxy served, the nearest
address in the header that isn't a trusted proxy itself; `request.peer_address`
keeps the connection's own. A request from anywhere else keeps its own address,
so a client can't claim another by sending the header.

```cpp
server.trusted_proxies({"127.0.0.1", "10.0.100.5"}); // a proxy on another server too
server.trusted_proxies({});                          // believe none
```

Apache's `ProxyPass` sends the header by default; nginx needs
`proxy_set_header X-Forwarded-For $proxy_add_x_forwarded_for;`.

## Response headers

Since 3.2.0 every answer carries these headers: the routes', the
documentation's, `/usage`'s, and oatpp's own errors (a method or path no route
has, a request it can't read):

```
Server: api
Strict-Transport-Security: max-age=31536000
X-Content-Type-Options: nosniff
X-Frame-Options: DENY
Content-Security-Policy: frame-ancestors 'none'
```

oatpp always sends a `Server` header and would say its name and version
(`oatpp/1.3.0`), so it gets a neutral one instead. oatpp's own errors answer
`{"error": "Not Found"}` (JSON) and no longer name oatpp or repeat the path.
Status lines carry the usual reason phrase (`200 OK`, `404 Not Found`), not
`Response`. The `frame-ancestors` policy only stops the pages being framed;
`/docs` still loads Swagger UI from its CDN.

Change them before `run()`:

```cpp
server.strict_transport_security(std::chrono::seconds{0}); // leave HSTS out: plain HTTP only
server.response_header("Server", "orders");               // another neutral name (can't be left out)
server.response_header("X-Frame-Options", "");             // an empty value leaves a header out
server.response_header("Referrer-Policy", "no-referrer");  // or adds another
```

Names are matched with case ignored. A name that isn't a header name, a value
with a control character, an empty `Server`, or `Content-Type` and
`Content-Length` (each answer's own) throw `std::invalid_argument`.

## Logging

oatpp, underneath, writes its errors and warnings to stderr; since 1.3.2 not its
info and debug messages, which it shows by default (such as `assignThreadToCpu
... error code - 22` in a container that doesn't let it pin threads).
`sc::rest_server::server::log_level(sc::log_level::debug)` brings them back, for every
server in the process; it can be called before or while one runs.

## JWT bearer authentication

Configure JWT before registering protected routes. The application supplies
credential validation; credentials are not built into the module.

```cpp
// The subject for the tokens' "sub" claim, such as the user's id; "" refuses the login.
std::string login(const std::string_view username, const std::string_view password) {
    if (const auto user = find_user(username, password)) return std::to_string(user->id);
    return {};
}

server.configure_jwt({
    .secret = jwt_secret,
    .access_token_lifetime = std::chrono::minutes{5},
    .refresh_token_lifetime = std::chrono::hours{3},
    .validate_credentials = login,
});
server.bearer_get("/account", account);
```

This registers `POST /create_token`, accepting JSON `username` and `password`,
and `POST /refresh_token`, accepting a JSON `refresh_token`. Successful
responses contain `access_token`, `refresh_token`, `expires_in`, and
`refresh_expires_in`. Protected routes require an `Authorization: Bearer
<access_token>` header. Their handlers get the verified token's payload as
`request.claims` (an `nlohmann::json`): `sub` is what `validate_credentials`
returned for the login (the user's id, say, or the username),
`source` the client IP address the token was issued to, plus `type`, `iat` and
`exp`. Every request also has the client's address as `request.remote_address`.
A refreshed access token gets the refreshing client's address; the refresh
token keeps the one it was first issued to. It is `null` for routes that aren't protected.

```cpp
sc::rest_server::response account(const sc::rest_server::request &request) {
    const auto username = request.claims.at("sub").get<std::string>();
    return {200, "Hello " + username};
}

server.bearer_get("/account", account);
```

The integration test requires `SC_REST_SERVER_TEST_JWT_SECRET` in the
build-server test environment. It uses only the test-local `test`/`test`
credential validator.


## A fixed bearer token

For a service other programs call with a shared secret (an agent, say), `bearer_token()` takes the
place of JWT (since 1.8.0): the `bearer_` routes want `Authorization: Bearer <token>`, compared in
constant time, and their handlers' `claims` are `{"sub": "token"}`. Not together with
`configure_jwt()`.

```cpp
server.bearer_token(settings.token);              // from a root-only configuration file
server.documentation_needs_token(true);           // list the bearer routes only with the token
server.get("/health", health, "Whether it's running (no token needed)");
server.bearer_get("/containers", containers, "Every instance with its state");
```
