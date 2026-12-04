/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <AK/Base64.h>
#include <AK/Time.h>
#include <LibCore/Environment.h>
#include <LibCore/EventLoop.h>
#include <LibCore/Socket.h>
#include <LibCore/TCPServer.h>
#include <LibCore/Timer.h>
#include <LibCrypto/Hash/Hash.h>
#include <LibHTTP/Cache/DiskCache.h>
#include <LibHTTP/Proxy.h>
#include <LibIPC/Transport.h>
#include <LibRequests/NetworkError.h>
#include <LibTest/TestCase.h>
#include <LibURL/Parser.h>
#include <RequestServer/CURL.h>
#include <RequestServer/ConnectionFromClient.h>
#include <RequestServer/ControlConnectionFromClient.h>
#include <RequestServer/Resolver.h>

#include <curl/curl.h>

// These tests run RequestServer's connections against servers on the loopback interface: an origin, and proxies that
// answer for the origin themselves rather than connect to it. So every connection that the origin sees is one that went
// around the proxy.

namespace {

enum class Role : u8 {
    Origin,
    HTTPProxy,
    SOCKS5Proxy,
};

// Answers every request for a path ending in "/slow" with the first half of a body, and holds the second half back
// until it is told to send it. Every other request is answered in full, and its connection kept open for another.
class LocalServer {
public:
    explicit LocalServer(Role role)
        : m_role(role)
    {
        m_server = MUST(Core::TCPServer::try_create());
        MUST(m_server->listen(IPv4Address { 127, 0, 0, 1 }, 0));
        m_port = *m_server->local_port();

        m_server->on_ready_to_accept = [this] {
            auto socket = MUST(m_server->accept());
            MUST(socket->set_blocking(false));

            auto connection = make<Connection>(move(socket));
            connection->stage = m_role == Role::SOCKS5Proxy ? Stage::SOCKS5Greeting : Stage::HTTP;
            connection->socket->on_ready_to_read = [this, connection = connection.ptr()] { on_ready_to_read(*connection); };
            m_connections.append(move(connection));
            ++m_connection_count;
        };
    }

    u16 port() const { return m_port; }

    URL::URL url(StringView path = "/"sv, StringView scheme = "http"sv) const
    {
        return URL::Parser::basic_parse(ByteString::formatted("{}://127.0.0.1:{}{}", scheme, m_port, path)).release_value();
    }

    HTTP::Proxy as_proxy(HTTP::Proxy::Type type) const
    {
        HTTP::Proxy proxy;
        proxy.type = type;
        proxy.host = "127.0.0.1"sv;
        proxy.port = m_port;
        return proxy;
    }

    // How many connections were ever made to this server, and how many of them neither side has closed.
    size_t connection_count() const { return m_connection_count; }
    size_t open_connection_count() const
    {
        size_t count = 0;
        for (auto const& connection : m_connections) {
            if (connection->socket->is_open())
                ++count;
        }
        return count;
    }

    Vector<ByteString> const& request_heads() const { return m_request_heads; }
    // The hosts that a SOCKS5 proxy was asked to connect to, as a name or an address.
    Vector<ByteString> const& socks_targets() const { return m_socks_targets; }
    size_t websocket_count() const { return m_websocket_count; }

    void finish_slow_responses()
    {
        for (auto& connection : m_connections) {
            if (!connection->has_slow_response || !connection->socket->is_open())
                continue;
            connection->has_slow_response = false;
            write(*connection, "world"sv);
        }
    }

    // Closes the listening socket and every connection, the way a proxy that exits does.
    void stop()
    {
        m_server->on_ready_to_accept = nullptr;
        m_server = nullptr;
        for (auto& connection : m_connections)
            close(*connection);
    }

private:
    enum class Stage : u8 {
        SOCKS5Greeting,
        SOCKS5Request,
        HTTP,
        WebSocket,
    };

    struct Connection {
        AK_ALLOC_WITH_KMALLOC;

        explicit Connection(NonnullOwnPtr<Core::TCPSocket> socket)
            : socket(move(socket))
        {
        }

        NonnullOwnPtr<Core::TCPSocket> socket;
        ByteBuffer input;
        Stage stage { Stage::HTTP };
        bool has_slow_response { false };
    };

    void close(Connection& connection)
    {
        connection.socket->on_ready_to_read = nullptr;
        connection.socket->close();
    }

    void write(Connection& connection, StringView data)
    {
        MUST(connection.socket->set_blocking(true));
        auto result = connection.socket->write_until_depleted(data.bytes());
        if (result.is_error()) {
            close(connection);
            return;
        }
        MUST(connection.socket->set_blocking(false));
    }

    void on_ready_to_read(Connection& connection)
    {
        auto buffer = MUST(ByteBuffer::create_uninitialized(4096));
        auto bytes = connection.socket->read_some(buffer);
        if (bytes.is_error()) {
            if (bytes.error().is_errno() && (bytes.error().code() == EAGAIN || bytes.error().code() == EINTR))
                return;
            close(connection);
            return;
        }
        if (bytes.value().is_empty()) {
            close(connection);
            return;
        }
        MUST(connection.input.try_append(bytes.value()));

        while (connection.socket->is_open() && process_input(connection)) { }
    }

    // Returns whether it consumed a whole message, so that there may be another to process.
    bool process_input(Connection& connection)
    {
        auto input = connection.input.bytes();

        switch (connection.stage) {
        case Stage::SOCKS5Greeting: {
            // VER, NMETHODS, METHODS...
            if (input.size() < 2 || input.size() < 2u + input[1])
                return false;
            VERIFY(input[0] == 5);
            consume(connection, 2u + input[1]);
            // No authentication required.
            write(connection, "\x05\x00"sv);
            connection.stage = Stage::SOCKS5Request;
            return true;
        }
        case Stage::SOCKS5Request: {
            // VER, CMD, RSV, ATYP, DST.ADDR, DST.PORT
            if (input.size() < 5)
                return false;
            VERIFY(input[0] == 5);
            VERIFY(input[1] == 1);
            size_t address_length = 0;
            ByteString target;
            if (input[3] == 1) {
                address_length = 4;
                if (input.size() < 4 + address_length + 2)
                    return false;
                target = IPv4Address { input[4], input[5], input[6], input[7] }.to_byte_string();
            } else if (input[3] == 3) {
                address_length = 1u + input[4];
                if (input.size() < 4 + address_length + 2)
                    return false;
                target = ByteString { StringView { input.slice(5, input[4]) } };
            } else {
                VERIFY_NOT_REACHED();
            }
            m_socks_targets.append(move(target));
            consume(connection, 4 + address_length + 2);
            // Succeeded, bound to 0.0.0.0:0.
            write(connection, StringView { "\x05\x00\x00\x01\x00\x00\x00\x00\x00\x00", 10 });
            connection.stage = Stage::HTTP;
            return true;
        }
        case Stage::HTTP: {
            auto request = StringView { input };
            auto head_end = request.find("\r\n\r\n"sv);
            if (!head_end.has_value())
                return false;
            auto head = ByteString { request.substring_view(0, *head_end) };
            consume(connection, *head_end + 4);
            m_request_heads.append(head);
            respond(connection, head);
            return true;
        }
        case Stage::WebSocket:
            // Nothing in these tests reads what a WebSocket sends.
            consume(connection, input.size());
            return false;
        }
        VERIFY_NOT_REACHED();
    }

    void respond(Connection& connection, ByteString const& head)
    {
        auto request_line = head.view().split_view("\r\n"sv).first();

        if (request_line.starts_with("CONNECT "sv)) {
            VERIFY(m_role == Role::HTTPProxy);
            // What follows on this connection is for the origin, which this proxy answers for.
            write(connection, "HTTP/1.1 200 Connection established\r\n\r\n"sv);
            return;
        }

        for (auto line : head.view().split_view("\r\n"sv)) {
            if (!line.starts_with("Sec-WebSocket-Key:"sv, CaseSensitivity::CaseInsensitive))
                continue;
            auto key = line.substring_view("Sec-WebSocket-Key:"sv.length()).trim_whitespace();
            auto accept_input = ByteString::formatted("{}258EAFA5-E914-47DA-95CA-C5AB0DC85B11", key);
            auto digest = Crypto::Hash::digest(Crypto::Hash::HashKind::SHA1, accept_input.bytes());
            auto accept = MUST(encode_base64(digest.bytes()));
            ++m_websocket_count;
            connection.stage = Stage::WebSocket;
            write(connection, ByteString::formatted("HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Accept: {}\r\n\r\n", accept));
            return;
        }

        auto target = request_line.split_view(' ')[1];
        if (target.ends_with("/slow"sv)) {
            connection.has_slow_response = true;
            write(connection, "HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\nContent-Length: 10\r\n\r\nhello"sv);
            return;
        }

        write(connection, "HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\nContent-Length: 5\r\n\r\nhello"sv);
    }

    void consume(Connection& connection, size_t count)
    {
        auto rest = MUST(ByteBuffer::copy(connection.input.bytes().slice(count)));
        connection.input = move(rest);
    }

    Role m_role;
    RefPtr<Core::TCPServer> m_server;
    u16 m_port { 0 };
    Vector<NonnullOwnPtr<Connection>> m_connections;
    size_t m_connection_count { 0 };
    size_t m_websocket_count { 0 };
    Vector<ByteString> m_request_heads;
    Vector<ByteString> m_socks_targets;
};

// A proxy on a port that nothing listens on.
HTTP::Proxy unreachable_proxy(HTTP::Proxy::Type type)
{
    LocalServer server { Role::HTTPProxy };
    auto proxy = server.as_proxy(type);
    server.stop();
    return proxy;
}

HTTP::ProxyConfiguration configuration_with(HTTP::Proxy const& proxy, Vector<ByteString> no_proxy = {})
{
    return HTTP::ProxyConfiguration { proxy, proxy, move(no_proxy) };
}

struct TestRequestServer {
    TestRequestServer()
    {
        static bool libcurl_initialized = [] {
            MUST(RequestServer::initialize_libcurl());
            return true;
        }();
        (void)libcurl_initialized;

        auto control_pair = MUST(IPC::Transport::create_paired());
        control_remote_transport = MUST(control_pair.remote_handle.create_transport());
        control_connection = RequestServer::ControlConnectionFromClient::construct(
            move(control_pair.local), connections, request_transfer_leases, Optional<HTTP::DiskCache&> {});

        auto pair = MUST(IPC::Transport::create_paired());
        remote_transport = MUST(pair.remote_handle.create_transport());
        connection = RequestServer::ConnectionFromClient::construct(
            move(pair.local), RequestServer::IsPrivate::No, RequestServer::SiteBinding::Unrestricted,
            connections, request_transfer_leases, Optional<HTTP::DiskCache&> {});
    }

    ~TestRequestServer()
    {
        // NB: The messages hold the pipes that the responses are written to.
        client_messages.clear();

        if (connection->is_open())
            connection->shutdown();
        if (control_connection->is_open())
            control_connection->shutdown();

        // The configuration belongs to the process, so it would outlive the test.
        RequestServer::set_proxy_configuration({});
    }

    // Sets the configuration the way the browser does, over the control connection.
    void set_proxy_configuration(HTTP::ProxyConfiguration configuration)
    {
        auto message = make<Messages::RequestServerControl::SetProxyConfiguration>(move(configuration));
        auto response = MUST(static_cast<RequestServerControlEndpoint::Stub&>(*control_connection).handle(move(message)));
        VERIFY(!response);
    }

    void start_request(u64 request_id, URL::URL url)
    {
        auto message = make<Messages::RequestServer::StartRequest>(
            request_id, ByteString { "GET" }, move(url), Vector<HTTP::Header> {}, ByteBuffer {},
            HTTP::CacheMode::NoStore, Optional<HTTP::NetworkIsolationKey> {}, HTTP::Cookie::IncludeCredentials::No, false, Optional<u32> {}, false, 0, HTTP::Cookie::SameSiteContext {});
        VERIFY(!MUST(static_cast<RequestServerEndpoint::Stub&>(*connection).handle(move(message))));
    }

    void ensure_connection(u64 request_id, URL::URL url)
    {
        auto message = make<Messages::RequestServer::EnsureConnection>(request_id, move(url), RequestServer::CacheLevel::CreateConnection);
        VERIFY(!MUST(static_cast<RequestServerEndpoint::Stub&>(*connection).handle(move(message))));
    }

    void resolve_host(u64 lookup_id, ByteString host)
    {
        auto message = make<Messages::RequestServer::ResolveHost>(lookup_id, move(host));
        VERIFY(!MUST(static_cast<RequestServerEndpoint::Stub&>(*connection).handle(move(message))));
    }

    // Asks for a WebSocket, and answers RequestServer's question about the cookies to send with its handshake.
    void websocket_connect(u64 websocket_id, URL::URL url)
    {
        auto message = make<Messages::RequestServer::WebsocketConnect>(
            websocket_id, move(url), Optional<HTTP::NetworkIsolationKey> {}, ByteString { "http://127.0.0.1" }, Vector<ByteString> {}, Vector<ByteString> {}, Vector<HTTP::Header> {}, 0, HTTP::Cookie::SameSiteContext {});
        VERIFY(!MUST(static_cast<RequestServerEndpoint::Stub&>(*connection).handle(move(message))));

        OwnPtr<Messages::RequestServerControlClient::RetrieveHttpCookie> cookie_request;
        spin_until([&] {
            (void)control_remote_transport->read_as_many_messages_as_possible_without_blocking([&](auto&& raw_message) {
                auto message = MUST(RequestServerControlClientEndpoint::decode_message(raw_message.bytes.bytes(), raw_message.attachments));
                if (!cookie_request && message->message_id() == Messages::RequestServerControlClient::RetrieveHttpCookie::static_message_id())
                    cookie_request = message.template release_nonnull<Messages::RequestServerControlClient::RetrieveHttpCookie>();
            });
            return cookie_request != nullptr;
        });
        if (!cookie_request)
            return;

        auto answer = make<Messages::RequestServerControl::RetrievedHttpCookie>(
            connection->client_id(), websocket_id, RequestServer::RequestType::WebSocket, cookie_request->cookie_request_id(), String {});
        auto response = MUST(static_cast<RequestServerControlEndpoint::Stub&>(*control_connection).handle(move(answer)));
        VERIFY(!response);
    }

    // Runs the event loop until the condition holds. Fails the test, and returns, if it does not hold in time.
    void spin_until(Function<bool()> condition)
    {
        // The transports of the client's side are not part of the event loop, so keep the loop from sleeping.
        auto wake_timer = Core::Timer::create_repeating(AK::Duration::from_milliseconds(5), [] { });
        wake_timer->start();

        auto deadline = MonotonicTime::now() + AK::Duration::from_seconds(20);
        bool timed_out = false;
        event_loop.spin_until([&] {
            if (condition())
                return true;
            timed_out = MonotonicTime::now() > deadline;
            return timed_out;
        });
        if (timed_out)
            FAIL("Timed out waiting for RequestServer");
    }

    // Runs the event loop until RequestServer has sent the client a message of this type that the predicate accepts,
    // and returns it. Returns nothing, having failed the test, if no such message arrives in time.
    template<typename MessageType>
    OwnPtr<MessageType> wait_for_client_message(Function<bool(MessageType&)> accepts)
    {
        OwnPtr<MessageType> result;
        spin_until([&] {
            (void)remote_transport->read_as_many_messages_as_possible_without_blocking([&](auto&& raw_message) {
                client_messages.append(MUST(RequestClientEndpoint::decode_message(raw_message.bytes.bytes(), raw_message.attachments)));
            });
            for (size_t i = 0; i < client_messages.size(); ++i) {
                if (client_messages[i]->message_id() != MessageType::static_message_id())
                    continue;
                if (!accepts(static_cast<MessageType&>(*client_messages[i])))
                    continue;
                auto message = client_messages.take(i);
                result = message.template release_nonnull<MessageType>();
                return true;
            }
            return false;
        });
        return result;
    }

    // The network error that the request finished with, or nothing if it finished without one.
    Optional<Requests::NetworkError> wait_for_request_finished(u64 request_id)
    {
        auto finished = wait_for_client_message<Messages::RequestClient::RequestFinished>([&](auto& message) { return message.request_id() == request_id; });
        if (!finished)
            return Requests::NetworkError::Unknown;
        return finished->network_error();
    }

    void wait_for_response_headers(u64 request_id)
    {
        (void)wait_for_client_message<Messages::RequestClient::HeadersBecameAvailable>([&](auto& message) { return message.request_id() == request_id; });
    }

    void wait_for_websocket_connected(u64 websocket_id)
    {
        (void)wait_for_client_message<Messages::RequestClient::WebsocketConnected>([&](auto& message) { return message.websocket_id() == websocket_id; });
    }

    // Whether the WebSocket was closed cleanly, with a closing handshake.
    bool wait_for_websocket_closed(u64 websocket_id)
    {
        auto closed = wait_for_client_message<Messages::RequestClient::WebsocketClosed>([&](auto& message) { return message.websocket_id() == websocket_id; });
        return closed && closed->clean();
    }

    Core::EventLoop event_loop;
    RequestServer::ConnectionFromClient::ConnectionMap connections;
    RequestServer::ConnectionFromClient::RequestTransferLeaseMap request_transfer_leases;
    OwnPtr<IPC::Transport> control_remote_transport;
    RefPtr<RequestServer::ControlConnectionFromClient> control_connection;
    OwnPtr<IPC::Transport> remote_transport;
    RefPtr<RequestServer::ConnectionFromClient> connection;
    Vector<NonnullOwnPtr<IPC::Message>> client_messages;
};

constexpr Array proxy_types {
    HTTP::Proxy::Type::HTTP,
    HTTP::Proxy::Type::SOCKS4,
    HTTP::Proxy::Type::SOCKS4A,
    HTTP::Proxy::Type::SOCKS5,
    HTTP::Proxy::Type::SOCKS5Hostname,
};

}

TEST_CASE(failures_of_a_proxy_have_their_own_network_error)
{
    using RequestServer::ThroughProxy;

    EXPECT(RequestServer::curl_code_to_network_error(CURLE_COULDNT_CONNECT) == Requests::NetworkError::UnableToConnect);
    EXPECT(RequestServer::curl_code_to_network_error(CURLE_COULDNT_CONNECT, ThroughProxy::No) == Requests::NetworkError::UnableToConnect);
    EXPECT(RequestServer::curl_code_to_network_error(CURLE_COULDNT_CONNECT, ThroughProxy::Yes) == Requests::NetworkError::UnableToConnectThroughProxy);
    EXPECT(RequestServer::curl_code_to_network_error(CURLE_PROXY, ThroughProxy::Yes) == Requests::NetworkError::UnableToConnectThroughProxy);
    EXPECT(RequestServer::curl_code_to_network_error(CURLE_COULDNT_RESOLVE_PROXY, ThroughProxy::Yes) == Requests::NetworkError::UnableToResolveProxy);

    // What goes wrong beyond the proxy is reported as it is without one.
    EXPECT(RequestServer::curl_code_to_network_error(CURLE_OPERATION_TIMEDOUT, ThroughProxy::Yes) == Requests::NetworkError::TimeoutReached);
    EXPECT(RequestServer::curl_code_to_network_error(CURLE_PEER_FAILED_VERIFICATION, ThroughProxy::Yes) == Requests::NetworkError::SSLVerificationFailed);
}

TEST_CASE(route_is_current_only_under_the_configuration_that_gives_it)
{
    auto url = URL::Parser::basic_parse("http://example.com/"sv).release_value();
    auto local_url = URL::Parser::basic_parse("http://localhost/"sv).release_value();

    HTTP::Proxy proxy;
    proxy.host = "proxy.example"sv;
    proxy.port = 3128;
    auto other_proxy = proxy;
    other_proxy.type = HTTP::Proxy::Type::SOCKS5Hostname;

    RequestServer::set_proxy_configuration({});
    EXPECT(RequestServer::is_current_proxy_route(url, {}));
    EXPECT(!RequestServer::is_current_proxy_route(url, proxy));

    RequestServer::set_proxy_configuration(configuration_with(proxy, { "localhost"sv }));
    EXPECT(RequestServer::is_current_proxy_route(url, proxy));
    EXPECT(!RequestServer::is_current_proxy_route(url, {}));
    EXPECT(!RequestServer::is_current_proxy_route(url, other_proxy));
    // A host on the bypass list is reached directly, with or without the proxy.
    EXPECT(RequestServer::is_current_proxy_route(local_url, {}));
    EXPECT(!RequestServer::is_current_proxy_route(local_url, proxy));

    RequestServer::set_proxy_configuration(HTTP::ProxyConfiguration::blocking_all_requests());
    EXPECT(!RequestServer::is_current_proxy_route(url, {}));
    EXPECT(!RequestServer::is_current_proxy_route(url, proxy));
    EXPECT(!RequestServer::is_current_proxy_route(local_url, {}));

    RequestServer::set_proxy_configuration({});
}

TEST_CASE(requests_go_to_the_proxy_and_never_to_the_origin)
{
    u64 request_id = 0;
    for (auto type : { HTTP::Proxy::Type::HTTP, HTTP::Proxy::Type::SOCKS5, HTTP::Proxy::Type::SOCKS5Hostname }) {
        TestRequestServer server;
        LocalServer origin { Role::Origin };
        LocalServer proxy { type == HTTP::Proxy::Type::HTTP ? Role::HTTPProxy : Role::SOCKS5Proxy };
        server.set_proxy_configuration(configuration_with(proxy.as_proxy(type)));

        server.start_request(++request_id, origin.url("/resource"sv));
        EXPECT(!server.wait_for_request_finished(request_id).has_value());

        EXPECT_EQ(proxy.request_heads().size(), 1u);
        EXPECT_EQ(origin.connection_count(), 0u);
        if (type != HTTP::Proxy::Type::HTTP)
            EXPECT(proxy.socks_targets().size() == 1 && proxy.socks_targets().first() == "127.0.0.1"sv);
    }
}

TEST_CASE(curl_does_not_apply_the_proxy_environment_by_itself)
{
    // The browser reads the proxy environment variables, and RequestServer is told the outcome, or what the user's
    // settings say instead. curl reads the same variables whenever it is not told otherwise, and must not act on them.
    LocalServer origin { Role::Origin };
    LocalServer proxy { Role::HTTPProxy };
    auto proxy_of_the_environment = unreachable_proxy(HTTP::Proxy::Type::HTTP).to_curl_url();
    for (auto name : { "all_proxy"sv, "http_proxy"sv })
        MUST(Core::Environment::set(name, proxy_of_the_environment, Core::Environment::Overwrite::Yes));
    for (auto name : { "no_proxy"sv, "NO_PROXY"sv })
        MUST(Core::Environment::set(name, "127.0.0.1"sv, Core::Environment::Overwrite::Yes));

    {
        TestRequestServer server;

        // No proxy is configured, so the request connects directly, whatever proxy the variables name.
        server.start_request(1, origin.url("/resource"sv));
        EXPECT(!server.wait_for_request_finished(1).has_value());
        EXPECT_EQ(origin.request_heads().size(), 1u);

        // A proxy is configured with nothing on its bypass list, so the request goes to it, whatever hosts the
        // variables exclude.
        server.set_proxy_configuration(configuration_with(proxy.as_proxy(HTTP::Proxy::Type::HTTP)));
        server.start_request(2, origin.url("/resource"sv));
        EXPECT(!server.wait_for_request_finished(2).has_value());
        EXPECT_EQ(proxy.request_heads().size(), 1u);

        server.websocket_connect(1, origin.url("/socket"sv, "ws"sv));
        server.wait_for_websocket_connected(1);
        EXPECT_EQ(proxy.websocket_count(), 1u);

        EXPECT_EQ(origin.connection_count(), 1u);
    }

    for (auto name : { "all_proxy"sv, "http_proxy"sv, "no_proxy"sv, "NO_PROXY"sv })
        MUST(Core::Environment::unset(name));
}

TEST_CASE(names_are_left_to_a_proxy_that_resolves_them)
{
    // NB: Nothing resolves a name under .invalid, so these requests only succeed if RequestServer does not try to.
    {
        TestRequestServer server;
        LocalServer proxy { Role::HTTPProxy };
        server.set_proxy_configuration(configuration_with(proxy.as_proxy(HTTP::Proxy::Type::HTTP)));

        server.start_request(1, URL::Parser::basic_parse("http://origin.invalid/resource"sv).release_value());
        EXPECT(!server.wait_for_request_finished(1).has_value());
        EXPECT(proxy.request_heads().size() == 1 && proxy.request_heads().first().starts_with("GET http://origin.invalid/resource "sv));
    }
    {
        TestRequestServer server;
        LocalServer proxy { Role::SOCKS5Proxy };
        server.set_proxy_configuration(configuration_with(proxy.as_proxy(HTTP::Proxy::Type::SOCKS5Hostname)));

        server.start_request(2, URL::Parser::basic_parse("http://origin.invalid/resource"sv).release_value());
        EXPECT(!server.wait_for_request_finished(2).has_value());
        EXPECT(proxy.socks_targets().size() == 1 && proxy.socks_targets().first() == "origin.invalid"sv);
    }
}

TEST_CASE(nothing_is_resolved_for_a_client_while_a_proxy_is_set)
{
    TestRequestServer server;
    LocalServer proxy { Role::HTTPProxy };

    auto resolved_addresses = [&](u64 lookup_id) -> Vector<ByteString> {
        server.resolve_host(lookup_id, "127.0.0.1"sv);
        auto resolved = server.wait_for_client_message<Messages::RequestClient::HostResolved>([&](auto& message) { return message.lookup_id() == lookup_id; });
        if (!resolved)
            return {};
        return resolved->addresses();
    };

    EXPECT_EQ(resolved_addresses(1).size(), 1u);

    server.set_proxy_configuration(configuration_with(proxy.as_proxy(HTTP::Proxy::Type::HTTP)));
    EXPECT(resolved_addresses(2).is_empty());

    server.set_proxy_configuration(HTTP::ProxyConfiguration::blocking_all_requests());
    EXPECT(resolved_addresses(3).is_empty());

    server.set_proxy_configuration({});
    EXPECT_EQ(resolved_addresses(4).size(), 1u);
}

TEST_CASE(unreachable_proxy_fails_requests_instead_of_connecting_directly)
{
    u64 request_id = 0;
    for (auto type : proxy_types) {
        TestRequestServer server;
        LocalServer origin { Role::Origin };
        server.set_proxy_configuration(configuration_with(unreachable_proxy(type)));

        // Opening a connection ahead of a request must not reach the origin either. Nothing reports how that went, but
        // the proxy has refused it by the time it has refused the request that follows.
        server.ensure_connection(++request_id, origin.url());

        server.start_request(++request_id, origin.url("/resource"sv));
        EXPECT(server.wait_for_request_finished(request_id) == Requests::NetworkError::UnableToConnectThroughProxy);

        EXPECT_EQ(origin.connection_count(), 0u);
    }
}

TEST_CASE(unreachable_proxy_fails_websockets_instead_of_connecting_directly)
{
    u64 websocket_id = 0;
    for (auto type : proxy_types) {
        TestRequestServer server;
        LocalServer origin { Role::Origin };
        server.set_proxy_configuration(configuration_with(unreachable_proxy(type)));

        server.websocket_connect(++websocket_id, origin.url("/socket"sv, "ws"sv));
        EXPECT(!server.wait_for_websocket_closed(websocket_id));
        EXPECT_EQ(origin.connection_count(), 0u);
    }
}

TEST_CASE(websockets_go_to_the_proxy_and_never_to_the_origin)
{
    u64 websocket_id = 0;
    for (auto type : { HTTP::Proxy::Type::HTTP, HTTP::Proxy::Type::SOCKS5Hostname }) {
        TestRequestServer server;
        LocalServer origin { Role::Origin };
        LocalServer proxy { type == HTTP::Proxy::Type::HTTP ? Role::HTTPProxy : Role::SOCKS5Proxy };
        server.set_proxy_configuration(configuration_with(proxy.as_proxy(type)));

        server.websocket_connect(++websocket_id, origin.url("/socket"sv, "ws"sv));
        server.wait_for_websocket_connected(websocket_id);

        EXPECT_EQ(proxy.websocket_count(), 1u);
        EXPECT_EQ(origin.connection_count(), 0u);
    }
}

TEST_CASE(proxy_that_stops_fails_later_requests_instead_of_connecting_directly)
{
    u64 request_id = 0;
    for (auto type : { HTTP::Proxy::Type::HTTP, HTTP::Proxy::Type::SOCKS5Hostname }) {
        TestRequestServer server;
        LocalServer origin { Role::Origin };
        LocalServer proxy { type == HTTP::Proxy::Type::HTTP ? Role::HTTPProxy : Role::SOCKS5Proxy };
        server.set_proxy_configuration(configuration_with(proxy.as_proxy(type)));

        // The first request leaves a connection to the proxy behind for the next one to use.
        server.start_request(++request_id, origin.url("/resource"sv));
        EXPECT(!server.wait_for_request_finished(request_id).has_value());
        EXPECT_EQ(proxy.open_connection_count(), 1u);

        proxy.stop();

        // The request that finds the kept connection dead fails one way or another.
        server.start_request(++request_id, origin.url("/resource"sv));
        EXPECT(server.wait_for_request_finished(request_id).has_value());

        // With that connection out of the way, the failure is the proxy's refusal.
        server.start_request(++request_id, origin.url("/resource"sv));
        EXPECT(server.wait_for_request_finished(request_id) == Requests::NetworkError::UnableToConnectThroughProxy);

        server.websocket_connect(1, origin.url("/socket"sv, "ws"sv));
        EXPECT(!server.wait_for_websocket_closed(1));

        EXPECT_EQ(origin.connection_count(), 0u);
    }
}

TEST_CASE(idle_connection_made_without_a_proxy_is_closed_when_one_is_set)
{
    TestRequestServer server;
    LocalServer origin { Role::Origin };
    LocalServer proxy { Role::HTTPProxy };

    server.start_request(1, origin.url("/resource"sv));
    EXPECT(!server.wait_for_request_finished(1).has_value());
    // The connection is kept for the next request to the origin.
    EXPECT_EQ(origin.connection_count(), 1u);
    EXPECT_EQ(origin.open_connection_count(), 1u);

    server.set_proxy_configuration(configuration_with(proxy.as_proxy(HTTP::Proxy::Type::HTTP)));
    server.spin_until([&] { return origin.open_connection_count() == 0; });
    EXPECT_EQ(origin.open_connection_count(), 0u);

    server.start_request(2, origin.url("/resource"sv));
    EXPECT(!server.wait_for_request_finished(2).has_value());
    EXPECT_EQ(proxy.request_heads().size(), 1u);
    EXPECT_EQ(origin.connection_count(), 1u);
    EXPECT_EQ(origin.request_heads().size(), 1u);
}

TEST_CASE(idle_connection_to_a_proxy_is_closed_when_the_proxy_is_changed)
{
    TestRequestServer server;
    LocalServer origin { Role::Origin };
    LocalServer proxy { Role::HTTPProxy };
    LocalServer other_proxy { Role::SOCKS5Proxy };
    server.set_proxy_configuration(configuration_with(proxy.as_proxy(HTTP::Proxy::Type::HTTP)));

    server.start_request(1, origin.url("/resource"sv));
    EXPECT(!server.wait_for_request_finished(1).has_value());
    EXPECT_EQ(proxy.open_connection_count(), 1u);

    server.set_proxy_configuration(configuration_with(other_proxy.as_proxy(HTTP::Proxy::Type::SOCKS5Hostname)));
    server.spin_until([&] { return proxy.open_connection_count() == 0; });
    EXPECT_EQ(proxy.open_connection_count(), 0u);

    server.start_request(2, origin.url("/resource"sv));
    EXPECT(!server.wait_for_request_finished(2).has_value());
    EXPECT_EQ(proxy.request_heads().size(), 1u);
    EXPECT_EQ(other_proxy.request_heads().size(), 1u);
    EXPECT_EQ(origin.connection_count(), 0u);
}

TEST_CASE(request_in_flight_fails_when_its_route_changes)
{
    TestRequestServer server;
    LocalServer origin { Role::Origin };
    LocalServer proxy { Role::HTTPProxy };

    // Without a proxy at first: the request is connected to the origin when the proxy is set.
    server.start_request(1, origin.url("/slow"sv));
    server.wait_for_response_headers(1);
    EXPECT_EQ(origin.open_connection_count(), 1u);

    server.set_proxy_configuration(configuration_with(proxy.as_proxy(HTTP::Proxy::Type::HTTP)));
    EXPECT(server.wait_for_request_finished(1) == Requests::NetworkError::ProxyConfigurationChanged);
    server.spin_until([&] { return origin.open_connection_count() == 0; });
    EXPECT_EQ(origin.open_connection_count(), 0u);

    // With the proxy: the request is connected to the proxy when the proxy is taken away.
    server.start_request(2, origin.url("/slow"sv));
    server.wait_for_response_headers(2);
    EXPECT_EQ(proxy.open_connection_count(), 1u);

    server.set_proxy_configuration({});
    EXPECT(server.wait_for_request_finished(2) == Requests::NetworkError::ProxyConfigurationChanged);
    server.spin_until([&] { return proxy.open_connection_count() == 0; });
    EXPECT_EQ(proxy.open_connection_count(), 0u);

    EXPECT_EQ(origin.connection_count(), 1u);
}

TEST_CASE(request_in_flight_carries_on_when_its_route_stays_the_same)
{
    TestRequestServer server;
    LocalServer origin { Role::Origin };
    LocalServer proxy { Role::HTTPProxy };

    server.start_request(1, origin.url("/slow"sv));
    server.wait_for_response_headers(1);

    // The origin is on the bypass list, so the request is still to be made directly.
    server.set_proxy_configuration(configuration_with(proxy.as_proxy(HTTP::Proxy::Type::HTTP), { "127.0.0.1"sv }));

    origin.finish_slow_responses();
    EXPECT(!server.wait_for_request_finished(1).has_value());
    EXPECT_EQ(origin.connection_count(), 1u);
    EXPECT(proxy.request_heads().is_empty());
}

TEST_CASE(websocket_is_dropped_when_its_route_changes)
{
    TestRequestServer server;
    LocalServer origin { Role::Origin };
    LocalServer proxy { Role::HTTPProxy };

    server.websocket_connect(1, origin.url("/socket"sv, "ws"sv));
    server.wait_for_websocket_connected(1);
    EXPECT_EQ(origin.websocket_count(), 1u);
    EXPECT_EQ(origin.open_connection_count(), 1u);

    server.set_proxy_configuration(configuration_with(proxy.as_proxy(HTTP::Proxy::Type::HTTP)));
    EXPECT(!server.wait_for_websocket_closed(1));
    server.spin_until([&] { return origin.open_connection_count() == 0; });
    EXPECT_EQ(origin.open_connection_count(), 0u);

    // The next one goes to the proxy, and is dropped in turn when the proxy is taken away.
    server.websocket_connect(2, origin.url("/socket"sv, "ws"sv));
    server.wait_for_websocket_connected(2);
    EXPECT_EQ(proxy.websocket_count(), 1u);

    server.set_proxy_configuration({});
    EXPECT(!server.wait_for_websocket_closed(2));
    server.spin_until([&] { return proxy.open_connection_count() == 0; });
    EXPECT_EQ(proxy.open_connection_count(), 0u);

    EXPECT_EQ(origin.connection_count(), 1u);
}

TEST_CASE(websocket_stays_open_when_its_route_stays_the_same)
{
    TestRequestServer server;
    LocalServer origin { Role::Origin };
    LocalServer proxy { Role::HTTPProxy };

    server.websocket_connect(1, origin.url("/socket"sv, "ws"sv));
    server.wait_for_websocket_connected(1);

    server.set_proxy_configuration(configuration_with(proxy.as_proxy(HTTP::Proxy::Type::HTTP), { "127.0.0.1"sv }));

    // A request through the event loop gives a wrongly dropped WebSocket the time to show.
    server.start_request(1, origin.url("/resource"sv));
    EXPECT(!server.wait_for_request_finished(1).has_value());
    EXPECT_EQ(origin.open_connection_count(), 2u);
}

TEST_CASE(configuration_that_blocks_all_requests_lets_nothing_connect)
{
    TestRequestServer server;
    LocalServer origin { Role::Origin };

    server.start_request(1, origin.url("/slow"sv));
    server.wait_for_response_headers(1);
    server.websocket_connect(1, origin.url("/socket"sv, "ws"sv));
    server.wait_for_websocket_connected(1);
    EXPECT_EQ(origin.connection_count(), 2u);

    server.set_proxy_configuration(HTTP::ProxyConfiguration::blocking_all_requests());

    // What was connected is cut off.
    EXPECT(server.wait_for_request_finished(1) == Requests::NetworkError::BlockedByProxyConfiguration);
    EXPECT(!server.wait_for_websocket_closed(1));
    server.spin_until([&] { return origin.open_connection_count() == 0; });
    EXPECT_EQ(origin.open_connection_count(), 0u);

    // And nothing connects anew.
    server.start_request(2, origin.url("/resource"sv));
    EXPECT(server.wait_for_request_finished(2) == Requests::NetworkError::BlockedByProxyConfiguration);
    server.websocket_connect(2, origin.url("/socket"sv, "ws"sv));
    EXPECT(!server.wait_for_websocket_closed(2));
    EXPECT_EQ(origin.connection_count(), 2u);
}
