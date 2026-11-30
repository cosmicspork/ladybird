/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "HeadlessTest.h"
#include <AK/HashTable.h>
#include <AK/LexicalPath.h>
#include <LibCore/Environment.h>
#include <LibCore/EventLoop.h>
#include <LibCore/File.h>
#include <LibGfx/SystemTheme.h>
#include <LibTest/TestCase.h>
#include <LibWebView/Application.h>
#include <LibWebView/HeadlessWebView.h>
#include <LibWebView/ProcessManager.h>
#include <LibWebView/ProxySettings.h>
#include <LibWebView/Settings.h>
#include <LibWebView/Utilities.h>

namespace {

class TestApplication : public Test::HeadlessApplication {
    WEB_VIEW_APPLICATION(TestApplication)

public:
    explicit TestApplication(Optional<ByteString> ladybird_binary_path)
        : Test::HeadlessApplication(move(ladybird_binary_path))
    {
    }

    virtual void create_platform_options(WebView::BrowserOptions& browser_options, WebView::RequestServerOptions&, WebView::WebContentOptions&) override
    {
        browser_options.headless_mode = WebView::HeadlessMode::Test;
        browser_options.disable_sql_database = WebView::DisableSQLDatabase::Yes;
    }
};

HashTable<pid_t> webrtc_helpers()
{
    HashTable<pid_t> pids;
    WebView::Application::process_manager().for_each_process([&](WebView::Process& process) {
        if (process.type() == WebView::ProcessType::WebRTCClient)
            pids.set(process.pid());
    });
    return pids;
}

#if defined(AK_OS_LINUX)
bool was_launched_without_network_access(pid_t pid)
{
    auto file = MUST(Core::File::open(ByteString::formatted("/proc/{}/cmdline", pid), Core::File::OpenMode::Read));
    auto command_line = MUST(file->read_until_eof());
    // The arguments are separated by NUL bytes.
    return StringView { command_line }.contains("--disable-network"sv);
}
#endif

}

static constexpr auto page_with_peer_connection = "<!DOCTYPE html><script>window.connection = new RTCPeerConnection();</script>"sv;

// A WebRTC helper cannot send anything through a proxy, so it has network access only while no proxy is configured. It
// keeps the access that it was launched with, so a change of proxy settings that takes the access away, or gives it
// back, has to end the helpers that are running.

TEST_CASE(webrtc_helper_does_not_outlive_a_change_of_its_network_access)
{
    // The environment wins over the proxy settings, so it must not name a proxy here.
    for (auto name : { "all_proxy"sv, "ALL_PROXY"sv, "http_proxy"sv, "https_proxy"sv, "HTTPS_PROXY"sv })
        TRY_OR_FAIL(Core::Environment::unset(name));

    Test::HeadlessTestEnvironment environment { "TestWebRTCHelperNetworkAccess"sv };

    auto app = TRY_OR_FAIL(environment.create_application<TestApplication>());

    auto theme_path = LexicalPath::join(WebView::s_ladybird_resource_root, "themes"sv, "Default.ini"sv);
    auto theme = TRY_OR_FAIL(Gfx::load_system_theme(theme_path.string()));

    auto view = WebView::HeadlessWebView::create(theme, { 800, 600 });
    size_t loads = 0;
    view->on_load_finish = [&](auto const&) { ++loads; };
    Core::EventLoop::current().spin_until([&] { return loads >= 1; });

    VERIFY(webrtc_helpers().is_empty());

    // Loads a page that makes a peer connection, and returns the helper that the renderer got for it.
    auto helper_for_a_new_page = [&] {
        auto loads_before = loads;
        view->load_html(page_with_peer_connection);
        Core::EventLoop::current().spin_until([&] { return loads > loads_before && webrtc_helpers().size() == 1; });
        return *webrtc_helpers().begin();
    };

    auto first_helper = helper_for_a_new_page();
#if defined(AK_OS_LINUX)
    VERIFY(!was_launched_without_network_access(first_helper));
#endif

    WebView::ProxySettings proxy_settings;
    proxy_settings.mode = WebView::ProxySettings::Mode::Manual;
    proxy_settings.type = "socks5h"_string;
    proxy_settings.host = "127.0.0.1"_string;
    proxy_settings.port = 9;
    WebView::Application::settings().set_proxy_settings(proxy_settings);
    Core::EventLoop::current().spin_until([&] { return !webrtc_helpers().contains(first_helper); });

    auto second_helper = helper_for_a_new_page();
    VERIFY(second_helper != first_helper);
#if defined(AK_OS_LINUX)
    VERIFY(was_launched_without_network_access(second_helper));
#endif

    // Another proxy leaves the helper as it is: it has no network access either way.
    proxy_settings.port = 10;
    WebView::Application::settings().set_proxy_settings(proxy_settings);
    VERIFY(helper_for_a_new_page() == second_helper);

    // A proxy that cannot be used blocks every request, and is no reason to let the helper onto the network.
    proxy_settings.port = 0;
    WebView::Application::settings().set_proxy_settings(proxy_settings);
    VERIFY(helper_for_a_new_page() == second_helper);

    WebView::Application::settings().set_proxy_settings({});
    Core::EventLoop::current().spin_until([&] { return !webrtc_helpers().contains(second_helper); });

    auto third_helper = helper_for_a_new_page();
    VERIFY(third_helper != second_helper);
#if defined(AK_OS_LINUX)
    VERIFY(!was_launched_without_network_access(third_helper));
#endif

    outln("PASS: a WebRTC helper is ended when the proxy settings take its network access away or give it back");
}
