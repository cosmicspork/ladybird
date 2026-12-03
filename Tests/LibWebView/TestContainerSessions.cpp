/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "HeadlessTest.h"
#include <AK/ByteBuffer.h>
#include <AK/ByteString.h>
#include <AK/IPv4Address.h>
#include <AK/JsonArray.h>
#include <AK/JsonObject.h>
#include <AK/JsonValue.h>
#include <AK/LexicalPath.h>
#include <AK/NonnullOwnPtr.h>
#include <AK/Vector.h>
#include <LibCore/EventLoop.h>
#include <LibCore/Socket.h>
#include <LibCore/TCPServer.h>
#include <LibFileSystem/FileSystem.h>
#include <LibGfx/SystemTheme.h>
#include <LibHTTP/Cookie/ParsedCookie.h>
#include <LibHTTP/HSTS/ParsedHSTSPolicy.h>
#include <LibRequests/RequestClient.h>
#include <LibTest/TestCase.h>
#include <LibURL/Parser.h>
#include <LibWebCommon/StorageAPI/SiteDataPolicy.h>
#include <LibWebView/Application.h>
#include <LibWebView/BrowsingSession.h>
#include <LibWebView/ContainerSessions.h>
#include <LibWebView/ContainerStore.h>
#include <LibWebView/CookieJar.h>
#include <LibWebView/HSTSStore.h>
#include <LibWebView/HeadlessWebView.h>
#include <LibWebView/PermissionManager.h>
#include <LibWebView/RequestServerManager.h>
#include <LibWebView/StorageJar.h>
#include <LibWebView/Utilities.h>
#include <LibWebView/WebContentClient.h>
#include <LibWebView/WebContentPage.h>

namespace {

using Web::StorageAPI::SiteDataPolicy;
using WebView::ContainerColor;
using WebView::ContainerId;
using WebView::IsPrivate;

// An application that keeps what it saves in a profile the test chose, so that a second one finds it again.
class PersistentApplication : public Test::HeadlessApplication {
    WEB_VIEW_APPLICATION(PersistentApplication)

public:
    explicit PersistentApplication(Optional<ByteString> ladybird_binary_path)
        : Test::HeadlessApplication(move(ladybird_binary_path))
    {
    }

    virtual void create_platform_options(WebView::BrowserOptions& browser_options, WebView::RequestServerOptions&, WebView::WebContentOptions& web_content_options) override
    {
        browser_options.headless_mode = WebView::HeadlessMode::Test;
        browser_options.disable_sql_database = WebView::DisableSQLDatabase::No;
        // NB: A test-mode application always gets a temporary profile.
        web_content_options.is_test_mode = WebView::IsTestMode::No;
    }
};

// An application whose pages may open tabs without the user having clicked anything.
class PopUpApplication : public Test::HeadlessApplication {
    WEB_VIEW_APPLICATION(PopUpApplication)

public:
    explicit PopUpApplication(Optional<ByteString> ladybird_binary_path)
        : Test::HeadlessApplication(move(ladybird_binary_path))
    {
    }

    virtual void create_platform_options(WebView::BrowserOptions& browser_options, WebView::RequestServerOptions&, WebView::WebContentOptions& web_content_options) override
    {
        browser_options.headless_mode = WebView::HeadlessMode::Test;
        browser_options.allow_popups = WebView::AllowPopups::Yes;
        browser_options.disable_sql_database = WebView::DisableSQLDatabase::Yes;
        web_content_options.is_test_mode = WebView::IsTestMode::Yes;
    }
};

// The page tells in its title what it found when it loaded: the cookies its request carried, the cookies script can
// read, and what the site had stored. With "?write=value" it then stores the value in each of those places, and keeps
// posting it to a BroadcastChannel. Every page reports the messages it hears on that channel, and which shared worker
// it is connected to.
constexpr auto page = R"html(<!DOCTYPE html><script>
const write = new URLSearchParams(location.search).get("write");
const report = {
    httpCookie: "COOKIE_HEADER_OF_REQUEST",
    scriptCookie: document.cookie,
    local: localStorage.getItem("value"),
    worker: null,
    heard: [],
    heardCount: 0,
};
let ready = false;
function show() {
    if (ready && report.worker !== null)
        document.title = "ready " + JSON.stringify(report);
}

const channel = new BroadcastChannel("containers");
channel.onmessage = event => {
    if (!report.heard.includes(event.data))
        report.heard.push(event.data);
    ++report.heardCount;
    show();
};

const worker = new SharedWorker("/worker.js", { name: "containers" });
worker.port.onmessage = event => {
    report.worker = event.data;
    show();
};

if (write !== null) {
    document.cookie = `script=${write}; path=/`;
    localStorage.setItem("value", write);
    setInterval(() => channel.postMessage(write), 10);
}
ready = true;
show();
</script>)html"sv;

constexpr auto worker_script = R"js(
const id = Math.random().toString(36).slice(2);
onconnect = event => event.ports[0].postMessage(id);
)js"sv;

class PageServer {
public:
    PageServer()
    {
        m_server = MUST(Core::TCPServer::try_create());
        MUST(m_server->listen(IPv4Address { 127, 0, 0, 1 }, 0));
        m_server->on_ready_to_accept = [this] {
            auto socket = MUST(m_server->accept());
            MUST(socket->set_blocking(false));
            m_connections.append(make<Connection>(move(socket)));
            auto& connection = *m_connections.last();
            connection.socket->on_ready_to_read = [this, &connection] { read_from(connection); };
        };
    }

    URL::URL url(StringView path_and_query) const
    {
        return URL::Parser::basic_parse(ByteString::formatted("http://127.0.0.1:{}{}", *m_server->local_port(), path_and_query)).release_value();
    }

private:
    struct Connection {
        AK_ALLOC_WITH_KMALLOC;

        NonnullOwnPtr<Core::TCPSocket> socket;
        ByteBuffer data {};
    };

    void read_from(Connection& connection)
    {
        auto buffer = MUST(ByteBuffer::create_uninitialized(16 * KiB));
        auto received = connection.socket->read_some(buffer);
        if (received.is_error() || received.value().is_empty()) {
            connection.socket->on_ready_to_read = nullptr;
            return;
        }
        connection.data.append(received.value());

        auto data = StringView { connection.data.bytes() };
        if (!data.contains("\r\n\r\n"sv))
            return;

        auto lines = data.split_view("\r\n"sv);
        auto path = lines[0].split_view(' ')[1];

        ByteString cookie_header;
        for (auto line : lines) {
            if (line.starts_with("Cookie: "sv, CaseSensitivity::CaseInsensitive))
                cookie_header = line.substring_view(8);
        }

        ByteString body;
        ByteString extra_headers;
        auto content_type = "text/html"sv;
        if (path.starts_with("/worker"sv)) {
            body = worker_script;
            content_type = "text/javascript"sv;
        } else {
            body = ByteString { page }.replace("COOKIE_HEADER_OF_REQUEST"sv, cookie_header, ReplaceMode::FirstOnly);
            if (auto query = path.find("?write="sv); query.has_value())
                extra_headers = ByteString::formatted("Set-Cookie: http={}; Path=/; HttpOnly\r\n", path.substring_view(*query + 7));
        }

        auto response = ByteString::formatted("HTTP/1.1 200 OK\r\nContent-Type: {}\r\nContent-Length: {}\r\nConnection: close\r\nCache-Control: no-store\r\n{}\r\n{}",
            content_type, body.length(), extra_headers, body);
        MUST(connection.socket->write_until_depleted(response.bytes()));
        connection.socket->on_ready_to_read = nullptr;
        connection.data.clear();
    }

    RefPtr<Core::TCPServer> m_server;
    Vector<NonnullOwnPtr<Connection>> m_connections;
};

struct PageReport {
    ByteString http_cookie;
    ByteString script_cookie;
    Optional<ByteString> local;
    ByteString worker;
    Vector<ByteString> heard;
    u64 heard_count { 0 };

    // What a page finds on a site that nothing was stored for.
    bool found_nothing() const
    {
        return http_cookie.is_empty() && script_cookie.is_empty() && !local.has_value();
    }
};

Optional<PageReport> report_of(WebView::HeadlessWebView const& tab)
{
    auto title = tab.title().to_byte_string();
    if (!title.starts_with("ready "sv))
        return {};

    auto json = MUST(JsonValue::from_string(title.substring_view(6)));
    auto const& object = json.as_object();
    auto optional_string = [&](StringView key) -> Optional<ByteString> {
        if (auto value = object.get_string(key); value.has_value())
            return value->to_byte_string();
        return {};
    };

    PageReport report;
    report.http_cookie = optional_string("httpCookie"sv).value();
    report.script_cookie = optional_string("scriptCookie"sv).value();
    report.local = optional_string("local"sv);
    report.worker = optional_string("worker"sv).value();
    object.get_array("heard"sv)->for_each([&](JsonValue const& value) { report.heard.append(value.as_string().to_byte_string()); });
    report.heard_count = object.get_integer<u64>("heardCount"sv).value();
    return report;
}

PageReport wait_for_report(WebView::HeadlessWebView const& tab)
{
    Optional<PageReport> report;
    Core::EventLoop::current().spin_until([&] {
        report = report_of(tab);
        return report.has_value();
    });
    return report.release_value();
}

int client_id_of(Requests::RequestClient& client)
{
    return client.send_sync<Messages::RequestServer::GetClientId>()->client_id();
}

auto const site_url = URL::Parser::basic_parse("https://shop.example/"sv).release_value();

Optional<String> cookie_value(WebView::BrowsingSession& session, StringView name)
{
    for (auto const& cookie : session.cookie_jar->get_all_cookies_webdriver(site_url)) {
        if (cookie.name == name)
            return cookie.value;
    }
    return {};
}

void set_cookie(WebView::BrowsingSession& session, StringView name, StringView value)
{
    HTTP::Cookie::ParsedCookie cookie {
        .name = MUST(String::from_utf8(name)),
        .value = MUST(String::from_utf8(value)),
        .expiry_time_from_max_age_attribute = UnixDateTime::now() + AK::Duration::from_seconds(3600),
    };
    session.cookie_jar->set_cookie(site_url, cookie, HTTP::Cookie::Source::Http, {}, HTTP::Cookie::SameSiteContext::same_site());
}

Optional<Utf16String> stored_item(WebView::BrowsingSession& session)
{
    return session.storage_jar->get_item(WebView::StorageEndpointType::LocalStorage, "https://shop.example"_string, "basket"_utf16);
}

void store_item(WebView::BrowsingSession& session, Utf16String value)
{
    session.storage_jar->set_item(WebView::StorageEndpointType::LocalStorage, "https://shop.example"_string, "basket"_utf16, move(value));
}

bool has_site_data_directory(WebView::Application& app, ContainerId container_id)
{
    auto name = ByteString::formatted("{}", container_id);
    return FileSystem::exists(LexicalPath::join(app.profile().paths().data, "Containers"sv, name).string())
        || FileSystem::exists(LexicalPath::join(app.profile().paths().config, "Containers"sv, name).string());
}

}

TEST_CASE(each_container_has_a_browsing_session_of_its_own)
{
    Test::HeadlessTestEnvironment environment { "TestContainerSessions"sv };
    auto app = TRY_OR_FAIL(environment.create_application());

    auto& containers = WebView::Application::containers();
    auto work = TRY_OR_FAIL(containers.add("Work"sv, ContainerColor::Blue));
    auto banking = TRY_OR_FAIL(containers.add("Banking"sv, ContainerColor::Green));

    auto& ordinary_session = WebView::Application::default_session();
    auto work_session = WebView::Application::session_for_new_view(IsPrivate::No, work.id);
    auto banking_session = WebView::Application::session_for_new_view(IsPrivate::No, banking.id);

    // A container has one session, however often it is asked for, and shares it with nothing.
    EXPECT_EQ(work_session.ptr(), WebView::Application::session_for_new_view(IsPrivate::No, work.id).ptr());
    EXPECT_NE(work_session.ptr(), &ordinary_session);
    EXPECT_NE(work_session.ptr(), banking_session.ptr());
    EXPECT_NE(work_session->id(), ordinary_session.id());
    EXPECT_NE(work_session->id(), banking_session->id());

    EXPECT_EQ(work_session->container_id(), work.id);
    EXPECT_EQ(banking_session->container_id(), banking.id);
    EXPECT(!ordinary_session.container_id().has_value());
    EXPECT_EQ(work_session->is_private(), IsPrivate::No);
    EXPECT_EQ(WebView::Application::session_for_new_view(IsPrivate::No).ptr(), &ordinary_session);

    // A private window has no containers.
    auto private_session = WebView::Application::session_for_new_view(IsPrivate::Yes, work.id);
    EXPECT_EQ(private_session.ptr(), WebView::Application::session_for_new_view(IsPrivate::Yes).ptr());
    EXPECT_EQ(private_session->is_private(), IsPrivate::Yes);
    EXPECT(!private_session->container_id().has_value());

    // Cookies, storage, HSTS policies and permission decisions of one are not those of another.
    set_cookie(*work_session, "account"sv, "work"sv);
    store_item(*work_session, "work basket"_utf16);
    work_session->hsts_store->store_policy("shop.example"_string, { AK::Duration::from_seconds(3600), false });
    work_session->permission_manager->set_decision(Web::Permissions::PermissionName::Geolocation, site_url.origin(), WebView::PermissionDecision::Allow);

    EXPECT_EQ(cookie_value(*work_session, "account"sv), "work"_string);
    EXPECT_EQ(stored_item(*work_session), "work basket"_utf16);
    EXPECT(work_session->hsts_store->is_known_hsts_host("shop.example"sv));
    EXPECT(work_session->permission_manager->decision(Web::Permissions::PermissionName::Geolocation, site_url.origin()) == WebView::PermissionDecision::Allow);

    for (auto* other_session : { &ordinary_session, banking_session.ptr(), private_session.ptr() }) {
        EXPECT(!cookie_value(*other_session, "account"sv).has_value());
        EXPECT(!stored_item(*other_session).has_value());
        EXPECT(!other_session->hsts_store->is_known_hsts_host("shop.example"sv));
        EXPECT(!other_session->permission_manager->decision(Web::Permissions::PermissionName::Geolocation, site_url.origin()).has_value());
    }

    // The requests that the browser itself makes for a container, such as for a download, carry that container's
    // cookies: RequestServer asks for them by the client, which belongs to the container's session.
    auto work_client = TRY_OR_FAIL(WebView::Application::request_server_client(IsPrivate::No, work.id));
    auto ordinary_client = TRY_OR_FAIL(WebView::Application::request_server_client());
    EXPECT_EQ(app->session_for_request_server_client(client_id_of(*work_client)).ptr(), work_session.ptr());
    EXPECT_EQ(app->session_for_request_server_client(client_id_of(*ordinary_client)).ptr(), &ordinary_session);
}

TEST_CASE(a_container_follows_the_rules_for_site_data)
{
    Test::HeadlessTestEnvironment environment { "TestContainerSessions"sv };
    auto app = TRY_OR_FAIL(environment.create_application());

    auto& containers = WebView::Application::containers();
    auto work = TRY_OR_FAIL(containers.add("Work"sv, ContainerColor::Blue));
    auto banking = TRY_OR_FAIL(containers.add("Banking"sv, ContainerColor::Green));
    auto& settings = WebView::Application::settings();

    // A container's cookie jar is its own, but the user's rules for cookies are the same in every tab.
    auto work_session = WebView::Application::session_for_new_view(IsPrivate::No, work.id);
    EXPECT_EQ(work_session->cookie_jar->site_data_rules().default_policy(), SiteDataPolicy::Allow);

    // A session that is already made is told when the rules change.
    settings.set_site_data_policy(SiteDataPolicy::Block);
    EXPECT_EQ(work_session->cookie_jar->site_data_rules().default_policy(), SiteDataPolicy::Block);

    // A session that is made later starts with the rules of that time.
    auto banking_session = WebView::Application::session_for_new_view(IsPrivate::No, banking.id);
    EXPECT_EQ(banking_session->cookie_jar->site_data_rules().default_policy(), SiteDataPolicy::Block);

    settings.set_site_data_policy(SiteDataPolicy::BlockThirdParty);
    EXPECT_EQ(work_session->cookie_jar->site_data_rules().default_policy(), SiteDataPolicy::BlockThirdParty);
    EXPECT_EQ(banking_session->cookie_jar->site_data_rules().default_policy(), SiteDataPolicy::BlockThirdParty);
    EXPECT_EQ(WebView::Application::default_session().cookie_jar->site_data_rules().default_policy(), SiteDataPolicy::BlockThirdParty);

    settings.set_site_data_policy(SiteDataPolicy::Allow);
}

TEST_CASE(a_container_that_the_store_does_not_hold_saves_nothing)
{
    Test::HeadlessTestEnvironment environment { "TestContainerSessions"sv };
    auto profile_path = LexicalPath::join(environment.directory(), "profile"sv).string();
    auto app = TRY_OR_FAIL(environment.create_application<PersistentApplication>(Array { "--profile-path"sv, StringView { profile_path } }));

    // A tab can outlive its container, and still needs a session that it shares with nothing.
    ContainerId removed_container = 41;
    auto session = WebView::Application::session_for_new_view(IsPrivate::No, removed_container);
    EXPECT_EQ(session->container_id(), removed_container);
    EXPECT_NE(session.ptr(), &WebView::Application::default_session());

    set_cookie(*session, "account"sv, "leftover"sv);
    session->permission_manager->set_decision(Web::Permissions::PermissionName::Geolocation, site_url.origin(), WebView::PermissionDecision::Allow);
    EXPECT_EQ(cookie_value(*session, "account"sv), "leftover"_string);
    EXPECT(!cookie_value(WebView::Application::default_session(), "account"sv).has_value());
    EXPECT(!has_site_data_directory(*app, removed_container));
}

TEST_CASE(each_container_keeps_its_http_cache_apart)
{
    Test::HeadlessTestEnvironment environment { "TestContainerSessions"sv };
    auto app = TRY_OR_FAIL(environment.create_application());

    auto& containers = WebView::Application::containers();
    auto work = TRY_OR_FAIL(containers.add("Work"sv, ContainerColor::Blue));
    auto banking = TRY_OR_FAIL(containers.add("Banking"sv, ContainerColor::Green));
    auto work_session = WebView::Application::session_for_new_view(IsPrivate::No, work.id);
    auto banking_session = WebView::Application::session_for_new_view(IsPrivate::No, banking.id);

    auto& manager = WebView::Application::request_server_manager();
    auto site = "https://shop.example"_utf16;
    auto ordinary_server = TRY_OR_FAIL(manager.instance_for_site(WebView::Application::default_session(), site));
    auto work_server = TRY_OR_FAIL(manager.instance_for_site(*work_session, site));
    auto banking_server = TRY_OR_FAIL(manager.instance_for_site(*banking_session, site));

    // The site has a RequestServer in each session, and each of those has a disk cache that only it opens.
    EXPECT_NE(work_server.ptr(), ordinary_server.ptr());
    EXPECT_NE(work_server.ptr(), banking_server.ptr());
    EXPECT_EQ(work_server.ptr(), TRY_OR_FAIL(manager.instance_for_site(*work_session, site)).ptr());

    EXPECT_NE(work_server->cache_path(), ordinary_server->cache_path());
    EXPECT_NE(work_server->cache_path(), banking_server->cache_path());
    EXPECT_NE(banking_server->cache_path(), ordinary_server->cache_path());
    for (auto const& server : { ordinary_server, work_server, banking_server })
        EXPECT(FileSystem::is_directory(LexicalPath::join(server->cache_path(), "Cache"sv).string()));

    // A container's caches are in a directory named by its ID, which is what removing the container deletes.
    auto caches_of_work = LexicalPath::join(WebView::RequestServerManager::container_caches_directory(), ByteString::formatted("{}", work.id)).string();
    EXPECT(work_server->cache_path().starts_with(caches_of_work));
    EXPECT(!LexicalPath { work_server->cache_path() }.basename().contains("shop"sv));

    // The RequestServer with no site of a container has no disk cache, as that of the ordinary session has none.
    auto work_browser_server = TRY_OR_FAIL(manager.browser_instance(*work_session));
    EXPECT_NE(work_browser_server.ptr(), TRY_OR_FAIL(manager.browser_instance(WebView::Application::default_session())).ptr());
    EXPECT(!FileSystem::exists(LexicalPath::join(work_browser_server->cache_path(), "Cache"sv).string()));
}

TEST_CASE(tabs_of_different_containers_share_no_site_data)
{
    Test::HeadlessTestEnvironment environment { "TestContainerSessions"sv, 120 };
    auto app = TRY_OR_FAIL(environment.create_application());
    auto theme = TRY_OR_FAIL(Gfx::load_system_theme(LexicalPath::join(WebView::s_ladybird_resource_root, "themes"sv, "Default.ini"sv).string()));

    auto& containers = WebView::Application::containers();
    auto work = TRY_OR_FAIL(containers.add("Work"sv, ContainerColor::Blue));
    auto banking = TRY_OR_FAIL(containers.add("Banking"sv, ContainerColor::Green));

    PageServer server;
    auto open = [&](StringView path_and_query, Optional<ContainerId> container_id, IsPrivate is_private = IsPrivate::No) {
        auto tab = WebView::HeadlessWebView::create(theme, { 800, 600 }, is_private, container_id);
        tab->load_from_browser_ui(server.url(path_and_query));
        return tab;
    };

    // The first tab of Work finds nothing, and stores "work" everywhere a site can store something.
    auto work_writer = open("/page?write=work"sv, work.id);
    auto work_writer_report = wait_for_report(*work_writer);
    EXPECT(work_writer_report.found_nothing());
    EXPECT_EQ(work_writer->container_id(), work.id);
    EXPECT_EQ(work_writer->page().client().session().container_id(), work.id);

    // A second tab of Work finds all of it, and joins the first one's shared worker and BroadcastChannel.
    auto work_reader = open("/page"sv, work.id);
    auto work_reader_report = wait_for_report(*work_reader);
    EXPECT(work_reader_report.http_cookie.contains("http=work"sv));
    EXPECT(work_reader_report.script_cookie.contains("script=work"sv));
    EXPECT_EQ(work_reader_report.local, "work"sv);
    EXPECT_EQ(work_reader_report.worker, work_writer_report.worker);
    Core::EventLoop::current().spin_until([&] { return report_of(*work_reader)->heard.contains_slow("work"sv); });

    // Tabs of another container, of no container and of a private window find nothing.
    auto banking_reader = open("/page"sv, banking.id);
    auto ordinary_reader = open("/page"sv, {});
    auto private_reader = open("/page"sv, {}, IsPrivate::Yes);
    Vector<WebView::HeadlessWebView*> other_tabs { banking_reader.ptr(), ordinary_reader.ptr(), private_reader.ptr() };
    Vector<ByteString> workers { work_writer_report.worker };
    for (auto* tab : other_tabs) {
        auto report = wait_for_report(*tab);
        EXPECT(report.found_nothing());
        // Each of them got a shared worker of its own.
        EXPECT(!workers.contains_slow(report.worker));
        workers.append(report.worker);
    }
    EXPECT_EQ(banking_reader->container_id(), banking.id);
    EXPECT(!ordinary_reader->container_id().has_value());
    EXPECT(!private_reader->container_id().has_value());

    // They hear none of the messages that keep reaching the second tab of Work.
    auto heard_so_far = report_of(*work_reader)->heard_count;
    Core::EventLoop::current().spin_until([&] { return report_of(*work_reader)->heard_count >= heard_so_far + 10; });
    for (auto* tab : other_tabs)
        EXPECT(report_of(*tab)->heard.is_empty());

    // What a tab of no container stores does not reach the containers either.
    auto ordinary_writer = open("/page?write=ordinary"sv, {});
    EXPECT(wait_for_report(*ordinary_writer).found_nothing());

    auto second_banking_reader = open("/page"sv, banking.id);
    EXPECT(wait_for_report(*second_banking_reader).found_nothing());

    auto third_work_reader = open("/page"sv, work.id);
    auto third_work_report = wait_for_report(*third_work_reader);
    EXPECT(third_work_report.http_cookie.contains("http=work"sv));
    EXPECT(!third_work_report.http_cookie.contains("ordinary"sv));
    EXPECT(!third_work_report.script_cookie.contains("ordinary"sv));
    EXPECT_EQ(third_work_report.local, "work"sv);

    Core::EventLoop::current().spin_until([&] { return report_of(*third_work_reader)->heard_count >= 10; });
    EXPECT_EQ(report_of(*third_work_reader)->heard, Vector<ByteString> { "work"sv });
}

TEST_CASE(a_page_opened_from_a_container_tab_stays_in_the_container)
{
    Test::HeadlessTestEnvironment environment { "TestContainerSessions"sv, 120 };
    auto app = TRY_OR_FAIL(environment.create_application<PopUpApplication>());
    auto theme = TRY_OR_FAIL(Gfx::load_system_theme(LexicalPath::join(WebView::s_ladybird_resource_root, "themes"sv, "Default.ini"sv).string()));

    auto work = TRY_OR_FAIL(WebView::Application::containers().add("Work"sv, ContainerColor::Blue));
    PageServer server;

    auto tab = WebView::HeadlessWebView::create(theme, { 800, 600 }, IsPrivate::No, work.id);
    tab->load_from_browser_ui(server.url("/page?write=work"sv));
    (void)wait_for_report(*tab);

    Vector<WebView::ViewImplementation*> opened_views;
    auto open_new_web_view = move(tab->on_new_web_view);
    tab->on_new_web_view = [&](auto activate_tab, auto hints, auto& traversable) {
        auto handle = open_new_web_view(activate_tab, hints, traversable);
        WebView::ViewImplementation::for_each_view([&](auto& view) {
            if (&view != tab.ptr() && !opened_views.contains_slow(&view))
                opened_views.append(&view);
            return IterationDecision::Continue;
        });
        return handle;
    };

    // A page that script opens, and a link that the user opens in a new tab.
    tab->run_javascript("window.open('/page', '_blank', 'noopener')"_string);
    Core::EventLoop::current().spin_until([&] { return opened_views.size() == 1; });
    tab->open_url_in_new_tab(server.url("/page"sv), Web::HTML::ActivateTab::No);
    Core::EventLoop::current().spin_until([&] {
        size_t count = 0;
        WebView::ViewImplementation::for_each_view([&](auto&) {
            ++count;
            return IterationDecision::Continue;
        });
        return count == 3;
    });

    WebView::ViewImplementation::for_each_view([&](auto& view) {
        EXPECT_EQ(view.container_id(), work.id);
        EXPECT_EQ(&view.session(), &tab->session());

        auto report = wait_for_report(static_cast<WebView::HeadlessWebView&>(view));
        if (&view != tab.ptr())
            EXPECT(report.http_cookie.contains("http=work"sv));
        return IterationDecision::Continue;
    });

    // A link that the user opens in a private window leaves the container.
    tab->open_url_in_new_window(server.url("/page"sv), IsPrivate::Yes);
    WebView::ViewImplementation* private_view = nullptr;
    Core::EventLoop::current().spin_until([&] {
        WebView::ViewImplementation::for_each_view([&](auto& view) {
            if (view.is_private() == IsPrivate::Yes)
                private_view = &view;
            return IterationDecision::Continue;
        });
        return private_view != nullptr;
    });
    EXPECT(!private_view->container_id().has_value());
    EXPECT(wait_for_report(static_cast<WebView::HeadlessWebView&>(*private_view)).found_nothing());
}

TEST_CASE(a_container_finds_its_site_data_again_after_a_restart)
{
    Test::HeadlessTestEnvironment environment { "TestContainerSessions"sv };
    auto profile_path = LexicalPath::join(environment.directory(), "profile"sv).string();
    Array arguments { "--profile-path"sv, StringView { profile_path } };

    ContainerId work_id = 0;
    ContainerId banking_id = 0;
    {
        auto app = TRY_OR_FAIL(environment.create_application<PersistentApplication>(arguments));
        auto& containers = WebView::Application::containers();
        EXPECT(containers.is_persistent());
        work_id = TRY_OR_FAIL(containers.add("Work"sv, ContainerColor::Blue)).id;
        banking_id = TRY_OR_FAIL(containers.add("Banking"sv, ContainerColor::Green)).id;
        TRY_OR_FAIL(containers.assign_site("shop.example"sv, work_id));

        auto work_session = WebView::Application::session_for_new_view(IsPrivate::No, work_id);
        set_cookie(*work_session, "account"sv, "work"sv);
        store_item(*work_session, "work basket"_utf16);
        work_session->hsts_store->store_policy("shop.example"_string, { AK::Duration::from_seconds(3600), false });
        work_session->permission_manager->set_decision(Web::Permissions::PermissionName::Geolocation, site_url.origin(), WebView::PermissionDecision::Allow);

        set_cookie(WebView::Application::default_session(), "account"sv, "ordinary"sv);
    }

    {
        auto app = TRY_OR_FAIL(environment.create_application<PersistentApplication>(arguments));
        auto& containers = WebView::Application::containers();
        EXPECT_EQ(containers.containers().size(), 2u);
        EXPECT_EQ(containers.find(work_id)->name, "Work"_string);
        EXPECT_EQ(containers.find(banking_id)->color, ContainerColor::Green);
        EXPECT_EQ(containers.site_assignments().container_for_host("www.shop.example"sv), work_id);

        auto work_session = WebView::Application::session_for_new_view(IsPrivate::No, work_id);
        EXPECT_EQ(cookie_value(*work_session, "account"sv), "work"_string);
        EXPECT_EQ(stored_item(*work_session), "work basket"_utf16);
        EXPECT(work_session->hsts_store->is_known_hsts_host("shop.example"sv));
        EXPECT(work_session->permission_manager->decision(Web::Permissions::PermissionName::Geolocation, site_url.origin()) == WebView::PermissionDecision::Allow);

        auto banking_session = WebView::Application::session_for_new_view(IsPrivate::No, banking_id);
        EXPECT(!cookie_value(*banking_session, "account"sv).has_value());
        EXPECT(!stored_item(*banking_session).has_value());
        EXPECT(!banking_session->hsts_store->is_known_hsts_host("shop.example"sv));
        EXPECT(!banking_session->permission_manager->decision(Web::Permissions::PermissionName::Geolocation, site_url.origin()).has_value());

        auto& ordinary_session = WebView::Application::default_session();
        EXPECT_EQ(cookie_value(ordinary_session, "account"sv), "ordinary"_string);
        EXPECT(!stored_item(ordinary_session).has_value());
        EXPECT(!ordinary_session.hsts_store->is_known_hsts_host("shop.example"sv));
    }
}

TEST_CASE(clearing_browsing_data_covers_the_containers_that_no_tab_has_used)
{
    Test::HeadlessTestEnvironment environment { "TestContainerSessions"sv };
    auto profile_path = LexicalPath::join(environment.directory(), "profile"sv).string();
    Array arguments { "--profile-path"sv, StringView { profile_path } };

    ContainerId work_id = 0;
    ContainerId banking_id = 0;
    {
        auto app = TRY_OR_FAIL(environment.create_application<PersistentApplication>(arguments));
        auto& containers = WebView::Application::containers();
        work_id = TRY_OR_FAIL(containers.add("Work"sv, ContainerColor::Blue)).id;
        banking_id = TRY_OR_FAIL(containers.add("Banking"sv, ContainerColor::Green)).id;
        for (auto container_id : { work_id, banking_id }) {
            auto session = WebView::Application::session_for_new_view(IsPrivate::No, container_id);
            set_cookie(*session, "account"sv, "saved"sv);
            store_item(*session, "saved basket"_utf16);
            session->hsts_store->store_policy("shop.example"_string, { AK::Duration::from_seconds(3600), false });
        }
    }

    {
        auto app = TRY_OR_FAIL(environment.create_application<PersistentApplication>(arguments));
        auto& sessions = WebView::Application::container_sessions();
        EXPECT(!sessions.session_if_made(work_id));
        EXPECT(!sessions.session_if_made(banking_id));

        // What the containers saved is counted, although no tab of this run is in one of them.
        Optional<u64> site_data_size;
        bool estimate_failed = false;
        app->estimate_browsing_data_size_accessed_since(UnixDateTime::earliest())
            ->when_resolved([&](WebView::Application::BrowsingDataSizes const& sizes) { site_data_size = sizes.total_site_data_size; })
            .when_rejected([&](Error const&) { estimate_failed = true; });
        Core::EventLoop::current().spin_until([&] { return site_data_size.has_value() || estimate_failed; });
        EXPECT(!estimate_failed);
        EXPECT(site_data_size.value_or(0) > 0);

        WebView::Application::ClearBrowsingDataOptions options;
        options.delete_site_data = WebView::Application::ClearBrowsingDataOptions::Delete::Yes;
        bool cleared = false;
        bool clearing_failed = false;
        app->clear_browsing_data(options)
            ->when_resolved([&](Empty) { cleared = true; })
            .when_rejected([&](Error const&) { clearing_failed = true; });
        Core::EventLoop::current().spin_until([&] { return cleared || clearing_failed; });
        EXPECT(!clearing_failed);

        for (auto container_id : { work_id, banking_id }) {
            auto session = sessions.session_if_made(container_id);
            VERIFY(session);
            EXPECT(!cookie_value(*session, "account"sv).has_value());
            EXPECT(!stored_item(*session).has_value());
            EXPECT(!session->hsts_store->is_known_hsts_host("shop.example"sv));
        }

        // The containers themselves stay.
        EXPECT(WebView::Application::containers().contains(work_id));
        EXPECT(WebView::Application::containers().contains(banking_id));
    }

    {
        // Nothing of it comes back with the next start.
        auto app = TRY_OR_FAIL(environment.create_application<PersistentApplication>(arguments));
        for (auto container_id : { work_id, banking_id }) {
            auto session = WebView::Application::session_for_new_view(IsPrivate::No, container_id);
            EXPECT(!cookie_value(*session, "account"sv).has_value());
            EXPECT(!stored_item(*session).has_value());
            EXPECT(!session->hsts_store->is_known_hsts_host("shop.example"sv));
        }
    }
}

TEST_CASE(removing_a_container_deletes_its_site_data)
{
    Test::HeadlessTestEnvironment environment { "TestContainerSessions"sv };
    auto profile_path = LexicalPath::join(environment.directory(), "profile"sv).string();
    Array arguments { "--profile-path"sv, StringView { profile_path } };

    ContainerId work_id = 0;
    ContainerId banking_id = 0;
    ContainerId shopping_id = 0;
    {
        auto app = TRY_OR_FAIL(environment.create_application<PersistentApplication>(arguments));
        auto& containers = WebView::Application::containers();
        work_id = TRY_OR_FAIL(containers.add("Work"sv, ContainerColor::Blue)).id;
        banking_id = TRY_OR_FAIL(containers.add("Banking"sv, ContainerColor::Green)).id;
        shopping_id = TRY_OR_FAIL(containers.add("Shopping"sv, ContainerColor::Pink)).id;
        for (auto container_id : { work_id, banking_id, shopping_id })
            set_cookie(*WebView::Application::session_for_new_view(IsPrivate::No, container_id), "account"sv, "saved"sv);
    }

    {
        auto app = TRY_OR_FAIL(environment.create_application<PersistentApplication>(arguments));
        for (auto container_id : { work_id, banking_id, shopping_id })
            EXPECT(has_site_data_directory(*app, container_id));

        // A container that no tab used in this run loses what it saved right away.
        TRY_OR_FAIL(WebView::Application::container_sessions().remove_container(banking_id));
        EXPECT(!WebView::Application::containers().contains(banking_id));
        EXPECT(!has_site_data_directory(*app, banking_id));

        // One whose session was made still has its files open. What they hold is erased right away, and the files
        // themselves go with the next start.
        auto work_session = WebView::Application::session_for_new_view(IsPrivate::No, work_id);
        store_item(*work_session, "work basket"_utf16);
        work_session->hsts_store->store_policy("shop.example"_string, { AK::Duration::from_seconds(3600), false });
        work_session->permission_manager->set_decision(Web::Permissions::PermissionName::Geolocation, site_url.origin(), WebView::PermissionDecision::Allow);
        EXPECT_EQ(cookie_value(*work_session, "account"sv), "saved"_string);

        TRY_OR_FAIL(app->remove_container(work_id));
        EXPECT(!WebView::Application::containers().contains(work_id));
        EXPECT(has_site_data_directory(*app, work_id));
        EXPECT(!cookie_value(*work_session, "account"sv).has_value());
        EXPECT(!stored_item(*work_session).has_value());
        EXPECT(!work_session->hsts_store->is_known_hsts_host("shop.example"sv));
        EXPECT(!work_session->permission_manager->decision(Web::Permissions::PermissionName::Geolocation, site_url.origin()).has_value());

        EXPECT(app->remove_container(work_id).is_error());
        EXPECT(has_site_data_directory(*app, shopping_id));
        EXPECT_EQ(cookie_value(*WebView::Application::session_for_new_view(IsPrivate::No, shopping_id), "account"sv), "saved"_string);
    }

    {
        // The next start deletes what was left, and nothing of the containers that are still there.
        auto app = TRY_OR_FAIL(environment.create_application<PersistentApplication>(arguments));
        EXPECT(!has_site_data_directory(*app, work_id));
        EXPECT(!has_site_data_directory(*app, banking_id));
        EXPECT(has_site_data_directory(*app, shopping_id));

        // A container made now is not given the ID of a removed one, and so finds none of its site data.
        auto second_work = TRY_OR_FAIL(WebView::Application::containers().add("Work"sv, ContainerColor::Blue));
        EXPECT_NE(second_work.id, work_id);
        EXPECT_NE(second_work.id, banking_id);
        auto second_work_session = WebView::Application::session_for_new_view(IsPrivate::No, second_work.id);
        EXPECT(!cookie_value(*second_work_session, "account"sv).has_value());
        EXPECT_EQ(cookie_value(*WebView::Application::session_for_new_view(IsPrivate::No, shopping_id), "account"sv), "saved"_string);
    }
}

TEST_CASE(removing_a_container_closes_its_tabs)
{
    Test::HeadlessTestEnvironment environment { "TestContainerSessions"sv, 120 };
    auto app = TRY_OR_FAIL(environment.create_application());
    auto theme = TRY_OR_FAIL(Gfx::load_system_theme(LexicalPath::join(WebView::s_ladybird_resource_root, "themes"sv, "Default.ini"sv).string()));

    auto& containers = WebView::Application::containers();
    auto work = TRY_OR_FAIL(containers.add("Work"sv, ContainerColor::Blue));
    auto banking = TRY_OR_FAIL(containers.add("Banking"sv, ContainerColor::Green));

    PageServer server;
    auto open = [&](StringView path_and_query, Optional<ContainerId> container_id) {
        auto tab = WebView::HeadlessWebView::create(theme, { 800, 600 }, IsPrivate::No, container_id);
        tab->load_from_browser_ui(server.url(path_and_query));
        return tab;
    };

    auto first_work_tab = open("/page?write=work"sv, work.id);
    auto second_work_tab = open("/page"sv, work.id);
    auto banking_tab = open("/page?write=banking"sv, banking.id);
    auto ordinary_tab = open("/page?write=ordinary"sv, {});
    for (auto* tab : { first_work_tab.ptr(), second_work_tab.ptr(), banking_tab.ptr(), ordinary_tab.ptr() })
        (void)wait_for_report(*tab);

    size_t closed_work_tabs = 0;
    bool closed_another_tab = false;
    first_work_tab->on_close = [&] { ++closed_work_tabs; };
    second_work_tab->on_close = [&] { ++closed_work_tabs; };
    banking_tab->on_close = [&] { closed_another_tab = true; };
    ordinary_tab->on_close = [&] { closed_another_tab = true; };

    auto work_session = WebView::Application::session_for_new_view(IsPrivate::No, work.id);
    TRY_OR_FAIL(app->remove_container(work.id));

    // Both tabs of the container go, and no tab of it is left that a page could be loaded in.
    Core::EventLoop::current().spin_until([&] { return closed_work_tabs == 2; });
    WebView::ViewImplementation::for_each_view([&](auto& view) {
        EXPECT(view.container_id() != work.id);
        return IterationDecision::Continue;
    });

    // What the container saved while its tabs were open is gone as well.
    EXPECT(work_session->cookie_jar->get_all_cookies_webdriver(server.url("/page"sv)).is_empty());

    // The tabs of the other container and those of no container stay, with what their sites stored.
    EXPECT(!closed_another_tab);
    EXPECT(banking_tab->page().is_open());
    EXPECT(ordinary_tab->page().is_open());

    auto banking_reader = open("/page"sv, banking.id);
    EXPECT(wait_for_report(*banking_reader).script_cookie.contains("script=banking"sv));
    auto ordinary_reader = open("/page"sv, {});
    EXPECT(wait_for_report(*ordinary_reader).script_cookie.contains("script=ordinary"sv));
}

namespace {

// Finds the tabs that the browser opened by itself, which a headless view keeps as views of its own.
class OpenedTabs {
public:
    void know(WebView::ViewImplementation& view) { m_known.append(&view); }

    size_t count_of_new_tabs() const
    {
        size_t count = 0;
        WebView::ViewImplementation::for_each_view([&](auto& view) {
            if (!m_known.contains_slow(&view))
                ++count;
            return IterationDecision::Continue;
        });
        return count;
    }

    // Waits for a tab that was not there before, and returns it.
    WebView::HeadlessWebView& wait_for_new_tab()
    {
        WebView::ViewImplementation* new_tab = nullptr;
        Core::EventLoop::current().spin_until([&] {
            WebView::ViewImplementation::for_each_view([&](auto& view) {
                if (m_known.contains_slow(&view))
                    return IterationDecision::Continue;
                new_tab = &view;
                return IterationDecision::Break;
            });
            return new_tab != nullptr;
        });
        m_known.append(new_tab);
        return static_cast<WebView::HeadlessWebView&>(*new_tab);
    }

private:
    Vector<WebView::ViewImplementation*> m_known;
};

}

TEST_CASE(a_page_of_an_assigned_site_opens_in_a_tab_of_its_container)
{
    Test::HeadlessTestEnvironment environment { "TestContainerSessions"sv, 120 };
    auto app = TRY_OR_FAIL(environment.create_application());
    auto theme = TRY_OR_FAIL(Gfx::load_system_theme(LexicalPath::join(WebView::s_ladybird_resource_root, "themes"sv, "Default.ini"sv).string()));

    auto& containers = WebView::Application::containers();
    auto work = TRY_OR_FAIL(containers.add("Work"sv, ContainerColor::Blue));
    auto banking = TRY_OR_FAIL(containers.add("Banking"sv, ContainerColor::Green));

    PageServer server;
    auto open = [&](StringView path_and_query, Optional<ContainerId> container_id, IsPrivate is_private = IsPrivate::No) {
        auto tab = WebView::HeadlessWebView::create(theme, { 800, 600 }, is_private, container_id);
        tab->load_from_browser_ui(server.url(path_and_query));
        return tab;
    };

    // While the site is assigned to no container, every tab shows it in the container that the tab is in.
    auto work_tab = open("/page?write=work"sv, work.id);
    auto banking_tab = open("/page?write=banking"sv, banking.id);
    auto ordinary_tab = open("/page?write=ordinary"sv, {});
    auto private_tab = open("/page?write=private"sv, {}, IsPrivate::Yes);

    OpenedTabs opened_tabs;
    bool closed_a_tab_that_showed_a_page = false;
    for (auto* tab : { work_tab.ptr(), banking_tab.ptr(), ordinary_tab.ptr(), private_tab.ptr() }) {
        EXPECT(wait_for_report(*tab).found_nothing());
        opened_tabs.know(*tab);
        tab->on_close = [&] { closed_a_tab_that_showed_a_page = true; };
    }
    EXPECT(opened_tabs.count_of_new_tabs() == 0);

    // The user says that the site always opens in Work, by any address of it.
    auto site = TRY_OR_FAIL(containers.assign_site(server.url("/somewhere"sv).serialize(), work.id));
    EXPECT_EQ(site, "127.0.0.1"_string);

    // A tab of no container that is asked for a page of the site does not load it. A new tab of Work does, with what
    // the site stored in Work.
    auto page_of_ordinary_tab = ordinary_tab->url();
    ordinary_tab->load_from_browser_ui(server.url("/page?from=ordinary"sv));
    auto& moved_from_ordinary = opened_tabs.wait_for_new_tab();
    EXPECT_EQ(moved_from_ordinary.container_id(), work.id);
    EXPECT_EQ(&moved_from_ordinary.session(), &work_tab->session());
    auto report = wait_for_report(moved_from_ordinary);
    EXPECT(report.http_cookie.contains("http=work"sv));
    EXPECT(report.script_cookie.contains("script=work"sv));
    EXPECT_EQ(report.local, "work"sv);
    EXPECT_EQ(moved_from_ordinary.url(), server.url("/page?from=ordinary"sv));

    // The tab that was asked keeps the page it was showing.
    EXPECT_EQ(ordinary_tab->url(), page_of_ordinary_tab);
    EXPECT(ordinary_tab->page().is_open());

    // The same goes for a tab of another container, and for a page that a page navigates to itself.
    banking_tab->run_javascript("location.href = '/page?from=banking'"_string);
    auto& moved_from_banking = opened_tabs.wait_for_new_tab();
    EXPECT_EQ(moved_from_banking.container_id(), work.id);
    EXPECT(wait_for_report(moved_from_banking).script_cookie.contains("script=work"sv));
    EXPECT_EQ(moved_from_banking.url(), server.url("/page?from=banking"sv));
    EXPECT_EQ(banking_tab->url(), server.url("/page?write=banking"sv));

    // A tab that has shown nothing yet was only opened for the page, and closes instead of staying behind empty.
    auto fresh_tab = WebView::HeadlessWebView::create(theme, { 800, 600 });
    opened_tabs.know(*fresh_tab);
    bool closed_fresh_tab = false;
    fresh_tab->on_close = [&] { closed_fresh_tab = true; };
    fresh_tab->load_from_browser_ui(server.url("/page?from=fresh"sv));
    auto& moved_from_fresh = opened_tabs.wait_for_new_tab();
    EXPECT_EQ(moved_from_fresh.container_id(), work.id);
    EXPECT(wait_for_report(moved_from_fresh).script_cookie.contains("script=work"sv));
    Core::EventLoop::current().spin_until([&] { return closed_fresh_tab; });

    // A tab of Work shows the page itself.
    work_tab->load_from_browser_ui(server.url("/page?from=work"sv));
    Core::EventLoop::current().spin_until([&] { return work_tab->url() == server.url("/page?from=work"sv) && report_of(*work_tab).has_value(); });
    EXPECT(report_of(*work_tab)->script_cookie.contains("script=work"sv));

    // A private window never leaves private browsing.
    private_tab->load_from_browser_ui(server.url("/page?from=private"sv));
    Core::EventLoop::current().spin_until([&] { return private_tab->url() == server.url("/page?from=private"sv) && report_of(*private_tab).has_value(); });
    EXPECT(report_of(*private_tab)->script_cookie.contains("script=private"sv));

    EXPECT(opened_tabs.count_of_new_tabs() == 0);
    EXPECT(!closed_a_tab_that_showed_a_page);

    // Once the site is assigned to nothing anymore, a tab shows it wherever it is asked for again.
    EXPECT(containers.unassign_site(site));
    ordinary_tab->load_from_browser_ui(server.url("/page?from=ordinary-again"sv));
    Core::EventLoop::current().spin_until([&] { return ordinary_tab->url() == server.url("/page?from=ordinary-again"sv) && report_of(*ordinary_tab).has_value(); });
    EXPECT(report_of(*ordinary_tab)->script_cookie.contains("script=ordinary"sv));
    EXPECT(opened_tabs.count_of_new_tabs() == 0);
}

TEST_CASE(a_tab_that_a_page_opens_for_an_assigned_site_is_in_its_container)
{
    Test::HeadlessTestEnvironment environment { "TestContainerSessions"sv, 120 };
    auto app = TRY_OR_FAIL(environment.create_application<PopUpApplication>());
    auto theme = TRY_OR_FAIL(Gfx::load_system_theme(LexicalPath::join(WebView::s_ladybird_resource_root, "themes"sv, "Default.ini"sv).string()));

    auto& containers = WebView::Application::containers();
    auto work = TRY_OR_FAIL(containers.add("Work"sv, ContainerColor::Blue));
    PageServer server;

    auto work_tab = WebView::HeadlessWebView::create(theme, { 800, 600 }, IsPrivate::No, work.id);
    work_tab->load_from_browser_ui(server.url("/page?write=work"sv));
    auto ordinary_tab = WebView::HeadlessWebView::create(theme, { 800, 600 });
    ordinary_tab->load_from_browser_ui(server.url("/page?write=ordinary"sv));
    (void)wait_for_report(*work_tab);
    (void)wait_for_report(*ordinary_tab);

    TRY_OR_FAIL(containers.assign_site("127.0.0.1"sv, work.id));

    // The tab that the page opens is one of no container, like the page's own. It closes before it loads anything,
    // and the page gets a tab of Work.
    ordinary_tab->run_javascript("window.open('/page?from=script', '_blank', 'noopener')"_string);

    WebView::ViewImplementation* tab_of_work = nullptr;
    Core::EventLoop::current().spin_until([&] {
        size_t count = 0;
        tab_of_work = nullptr;
        WebView::ViewImplementation::for_each_view([&](auto& view) {
            ++count;
            if (&view != work_tab.ptr() && view.container_id() == work.id)
                tab_of_work = &view;
            return IterationDecision::Continue;
        });
        return tab_of_work != nullptr && count == 3;
    });

    auto& opened_tab = static_cast<WebView::HeadlessWebView&>(*tab_of_work);
    auto report = wait_for_report(opened_tab);
    EXPECT(report.script_cookie.contains("script=work"sv));
    EXPECT(!report.script_cookie.contains("ordinary"sv));
    EXPECT_EQ(opened_tab.url(), server.url("/page?from=script"sv));
    EXPECT_EQ(ordinary_tab->url(), server.url("/page?write=ordinary"sv));

    // A link that the user opens in a new tab goes the same way.
    ordinary_tab->open_url_in_new_tab(server.url("/page?from=link"sv), Web::HTML::ActivateTab::No);
    WebView::ViewImplementation* second_tab_of_work = nullptr;
    Core::EventLoop::current().spin_until([&] {
        size_t count = 0;
        second_tab_of_work = nullptr;
        WebView::ViewImplementation::for_each_view([&](auto& view) {
            ++count;
            if (&view != work_tab.ptr() && &view != tab_of_work && view.container_id() == work.id)
                second_tab_of_work = &view;
            return IterationDecision::Continue;
        });
        return second_tab_of_work != nullptr && count == 4;
    });
    EXPECT(wait_for_report(static_cast<WebView::HeadlessWebView&>(*second_tab_of_work)).script_cookie.contains("script=work"sv));
}
