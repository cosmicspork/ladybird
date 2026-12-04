/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <LibTest/TestCase.h>

#include <AK/HashMap.h>
#include <AK/MemoryStream.h>
#include <LibHTTP/Proxy.h>
#include <LibIPC/Decoder.h>
#include <LibIPC/Encoder.h>
#include <LibURL/Parser.h>

static HTTP::ProxyConfiguration configuration_from(HashMap<StringView, StringView> const& environment)
{
    return HTTP::ProxyConfiguration::from_environment([&](StringView name) { return environment.get(name); });
}

static URL::URL url(StringView string)
{
    return URL::Parser::basic_parse(string).release_value();
}

static HTTP::ProxyConfiguration round_trip(HTTP::ProxyConfiguration const& configuration)
{
    IPC::MessageBuffer message;
    IPC::Encoder encoder { message };
    MUST(encoder.encode(configuration));
    Queue<IPC::Attachment> attachments;
    FixedMemoryStream stream { message.data().span() };
    IPC::Decoder decoder { stream, attachments };
    return MUST(decoder.decode<HTTP::ProxyConfiguration>());
}

TEST_CASE(parse_proxy)
{
    auto proxy = HTTP::Proxy::parse("proxy.example:3128"sv);
    EXPECT(proxy.has_value());
    EXPECT_EQ(proxy->type, HTTP::Proxy::Type::HTTP);
    EXPECT_EQ(proxy->host, "proxy.example"sv);
    EXPECT_EQ(proxy->port, 3128);
    EXPECT_EQ(proxy->to_curl_url(), "http://proxy.example:3128"sv);

    proxy = HTTP::Proxy::parse("SOCKS5H://user:pass@Proxy.Example/"sv);
    EXPECT(proxy.has_value());
    EXPECT_EQ(proxy->type, HTTP::Proxy::Type::SOCKS5Hostname);
    EXPECT_EQ(proxy->host, "proxy.example"sv);
    EXPECT_EQ(proxy->port, 1080);
    EXPECT_EQ(proxy->userinfo, "user:pass"sv);
    EXPECT_EQ(proxy->to_curl_url(), "socks5h://user:pass@proxy.example:1080"sv);

    proxy = HTTP::Proxy::parse("https://[::1]"sv);
    EXPECT(proxy.has_value());
    EXPECT_EQ(proxy->host, "::1"sv);
    EXPECT_EQ(proxy->port, 443);
    EXPECT_EQ(proxy->to_curl_url(), "https://[::1]:443"sv);

    EXPECT(!HTTP::Proxy::parse(""sv).has_value());
    EXPECT(!HTTP::Proxy::parse("ftp://proxy.example"sv).has_value());
    EXPECT(!HTTP::Proxy::parse("proxy.example:0"sv).has_value());
    EXPECT(!HTTP::Proxy::parse("proxy.example:99999"sv).has_value());
    EXPECT(!HTTP::Proxy::parse("http://:8080"sv).has_value());
    EXPECT(!HTTP::Proxy::parse("http://[::1:8080"sv).has_value());
    EXPECT(!HTTP::Proxy::parse("http://2001:db8::1:8080"sv).has_value());
}

TEST_CASE(parse_proxy_with_ipv6_zone)
{
    auto proxy = HTTP::Proxy::parse("http://[fe80::1%25eth0]:3128"sv);
    EXPECT(proxy.has_value());
    EXPECT_EQ(proxy->host, "fe80::1%25eth0"sv);
    EXPECT_EQ(proxy->to_curl_url(), "http://[fe80::1%25eth0]:3128"sv);
}

TEST_CASE(parse_proxy_with_percent_encoded_host)
{
    auto proxy = HTTP::Proxy::parse("http://%6cocal%2EHost:3128"sv);
    EXPECT(proxy.has_value());
    EXPECT_EQ(proxy->host, "local.host"sv);
    EXPECT_EQ(proxy->to_curl_url(), "http://local.host:3128"sv);
}

TEST_CASE(proxy_hostname_resolution)
{
    EXPECT(HTTP::Proxy::parse("http://proxy"sv)->resolves_hostnames());
    EXPECT(HTTP::Proxy::parse("https://proxy"sv)->resolves_hostnames());
    EXPECT(HTTP::Proxy::parse("socks4a://proxy"sv)->resolves_hostnames());
    EXPECT(HTTP::Proxy::parse("socks5h://proxy"sv)->resolves_hostnames());
    EXPECT(!HTTP::Proxy::parse("socks4://proxy"sv)->resolves_hostnames());
    EXPECT(!HTTP::Proxy::parse("socks5://proxy"sv)->resolves_hostnames());
}

TEST_CASE(proxy_environment_precedence)
{
    auto configuration = configuration_from({ { "all_proxy"sv, "socks5://all"sv }, { "https_proxy"sv, "http://secure"sv } });
    EXPECT_EQ(configuration.proxy_for(url("http://example.com"sv))->host, "all"sv);
    EXPECT_EQ(configuration.proxy_for(url("ws://example.com"sv))->host, "all"sv);
    EXPECT_EQ(configuration.proxy_for(url("https://example.com"sv))->host, "secure"sv);
    EXPECT_EQ(configuration.proxy_for(url("wss://example.com"sv))->host, "secure"sv);
    EXPECT(!configuration.proxy_for(url("file:///etc/passwd"sv)).has_value());

    configuration = configuration_from({ { "HTTP_PROXY"sv, "http://upper"sv }, { "HTTPS_PROXY"sv, "http://upper"sv } });
    EXPECT(!configuration.proxy_for(url("http://example.com"sv)).has_value());
    EXPECT_EQ(configuration.proxy_for(url("https://example.com"sv))->host, "upper"sv);
}

TEST_CASE(proxy_environment_that_cannot_be_parsed_blocks_all_requests)
{
    // A variable that asks for a proxy must never result in direct connections, whatever the other variables say.
    for (auto value : { "ftp://invalid"sv, "socks5://"sv, "http://proxy:0"sv, "http://proxy:port"sv, "http://[::1"sv, "::1:3128"sv }) {
        for (auto name : { "all_proxy"sv, "ALL_PROXY"sv, "http_proxy"sv, "https_proxy"sv, "HTTPS_PROXY"sv }) {
            auto configuration = configuration_from({ { name, value } });
            EXPECT(configuration.blocks_all_requests());
            EXPECT(!configuration.is_empty());
        }
    }

    auto configuration = configuration_from({ { "all_proxy"sv, "http://proxy"sv }, { "https_proxy"sv, "ftp://invalid"sv } });
    EXPECT(configuration.blocks_all_requests());
    EXPECT(!configuration.proxy_for(url("http://example.com"sv)).has_value());

    // A variable that is not consulted, or that is set to nothing, asks for no proxy.
    EXPECT(configuration_from({ { "HTTP_PROXY"sv, "ftp://invalid"sv } }).is_empty());
    EXPECT(configuration_from({ { "all_proxy"sv, "  "sv } }).is_empty());
    EXPECT(configuration_from({ { "no_proxy"sv, "ftp://invalid"sv } }).is_empty());

    // As with libcurl, the lowercase name wins when both are set, so only it is looked at.
    EXPECT(!configuration_from({ { "all_proxy"sv, "http://proxy"sv }, { "ALL_PROXY"sv, "ftp://invalid"sv } }).blocks_all_requests());
}

TEST_CASE(no_proxy_matching)
{
    auto configuration = configuration_from({
        { "all_proxy"sv, "http://proxy"sv },
        { "no_proxy"sv, "localhost, .internal.example corp.example.,10.0.0.0/8 ::1 192.168.1.1"sv },
    });

    auto is_proxied = [&](StringView string) { return configuration.proxy_for(url(string)).has_value(); };

    EXPECT(!is_proxied("http://localhost/"sv));
    EXPECT(!is_proxied("http://LOCALHOST./"sv));
    EXPECT(is_proxied("http://notlocalhost/"sv));
    EXPECT(!is_proxied("http://internal.example/"sv));
    EXPECT(!is_proxied("http://a.internal.example/"sv));
    EXPECT(!is_proxied("https://b.corp.example/"sv));
    EXPECT(is_proxied("https://xcorp.example/"sv));
    EXPECT(!is_proxied("http://10.1.2.3/"sv));
    EXPECT(is_proxied("http://11.1.2.3/"sv));
    EXPECT(!is_proxied("http://[::1]/"sv));
    EXPECT(is_proxied("http://[::2]/"sv));
    EXPECT(!is_proxied("http://192.168.1.1/"sv));
    EXPECT(is_proxied("http://192.168.1.2/"sv));

    configuration = configuration_from({ { "all_proxy"sv, "http://proxy"sv }, { "NO_PROXY"sv, "*"sv } });
    EXPECT(!is_proxied("https://example.com/"sv));
}

TEST_CASE(configuration_that_blocks_all_requests)
{
    EXPECT(!HTTP::ProxyConfiguration {}.blocks_all_requests());
    EXPECT(HTTP::ProxyConfiguration {}.is_empty());
    EXPECT(!configuration_from({ { "all_proxy"sv, "http://proxy"sv } }).blocks_all_requests());

    // It names no proxy, but it must not be mistaken for a configuration that lets requests connect directly.
    auto configuration = HTTP::ProxyConfiguration::blocking_all_requests();
    EXPECT(configuration.blocks_all_requests());
    EXPECT(!configuration.is_empty());
    EXPECT(!configuration.proxy_for(url("https://example.com/"sv)).has_value());
}

TEST_CASE(configuration_survives_ipc)
{
    auto blocking = round_trip(HTTP::ProxyConfiguration::blocking_all_requests());
    EXPECT(blocking.blocks_all_requests());
    EXPECT(!blocking.is_empty());

    auto empty = round_trip({});
    EXPECT(!empty.blocks_all_requests());
    EXPECT(empty.is_empty());

    auto configuration = round_trip(configuration_from({
        { "http_proxy"sv, "socks5h://[::1]:9050"sv },
        { "https_proxy"sv, "http://proxy:3128"sv },
        { "no_proxy"sv, "localhost,10.0.0.0/8"sv },
    }));
    EXPECT(!configuration.blocks_all_requests());
    EXPECT_EQ(configuration.http_proxy()->to_curl_url(), "socks5h://[::1]:9050"sv);
    EXPECT_EQ(configuration.https_proxy()->to_curl_url(), "http://proxy:3128"sv);
    EXPECT_EQ(configuration.no_proxy(), (Vector<ByteString> { "localhost"sv, "10.0.0.0/8"sv }));
}
