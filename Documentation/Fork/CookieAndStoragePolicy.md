# Cookie and storage policy

Status: the cookie policy is implemented, and it also decides which sites may use storage. Storage partitioning and
clearing a site's data when its last tab closes are designed here and not built yet. Tracked in the fork's issue #5.

## Problem

A site that is embedded in many other sites can follow a user across them if it can keep state in the browser. The user
has no say in which sites may keep cookies, and no way to stop the content of other sites on a page from keeping any.

## What upstream already does

Checked against upstream `b1e0374` (2026-11-25).

- Cookies are partitioned by top-level site. `HTTP::Cookie::PartitionContext` (`Libraries/LibHTTP/Cookie/Cookie.h`)
  carries the top-level site and whether the context has an ancestor of another site, and `WebView::CookieJar` keys a
  cookie set in a third-party context by that site. A third-party context never sees the cookies its site keeps as a
  first party. This is the behavior of Firefox's Total Cookie Protection, and it is always on.
- Every cookie goes through the cookie jar of its session in the browser process: the cookies of HTTP requests and
  responses through `Application::configure_request_server_control_client()`, and `document.cookie` and the Cookie Store
  API through `WebContentPage` and `WebWorkerClient`. The browser process works out the partition context itself; it
  does not take a renderer's word for it.
- The HTTP disk cache and connections are partitioned by `HTTP::NetworkIsolationKey`.
- `localStorage`, `sessionStorage`, IndexedDB, the Cache API, service workers, shared workers and `BroadcastChannel` are
  keyed by origin only. `Web::StorageAPI::StorageKey` is an origin, with a note that it is expected to gain the
  top-level site. Step 3 of "obtain a storage key" ("if the user has disabled storage, then return failure") is a
  FIXME.
- There is no user setting for any of this.

So the issue's "no storage partitioning" is half true: cookies are partitioned, other storage is not, and nothing can be
blocked.

## Design

### Policies

One policy decides for every site, and the user can make exceptions for single sites.

| Policy | A page of the site | Content of other sites on the page |
|--------|--------------------|------------------------------------|
| `allow` | keeps its cookies and storage | keeps cookies in the partition of the page's site, and uses its storage |
| `block-third-party` | keeps its cookies and storage | reads and sets no cookies, and has no storage |
| `block` | reads and sets no cookies, and has no storage | reads and sets no cookies, and has no storage |

`allow` is what upstream does, and is the default of this series. The fork's own default belongs in the final
`Meta: Apply privacy fork defaults` series.

"Content of other sites" is what the cookie jar already calls a third-party context: its site is not the top-level
site, or one of its ancestors is of another site.

Blocking hides cookies and storage; it does not delete them. A cookie a site kept while it was allowed to is in the jar
until it expires or the user clears it, and is used again if the site is allowed again. The same goes for what a site
kept in storage.

### Exceptions

An exception is for the pages of a site, that is, for a top-level site. It replaces the default policy for everything
on those pages, the content of other sites included. An exception to `block-third-party` that says `allow` for
`shop.example` lets the payment frame on the shop's pages keep its (partitioned) cookies. An exception for
`tracker.example` does nothing for or against its frames on other sites.

This is the same rule as per-site JavaScript control (issue #4): the site in the address bar decides.

A site is kept as the registrable domain of what the user typed (`www.example.com` and `https://example.com:8443/x`
both become `example.com`), or as the host where there is no registrable domain (`localhost`, an IP address). It covers
every scheme. A public suffix such as `com` is refused.

### Where the decision is made

- **Rust**, `Libraries/LibWebCommon/SiteDataPolicy/Rust` (`libwebcommon_site_data_policy_rust`): the policies, the
  rules with their exceptions, and the decisions: `cookie_access()` and `storage_access()`. Asked with the serialized
  top-level site and whether the context is a third party, each answers `Denied`, `FirstParty` or `Partitioned`. It
  does no I/O and has no unsafe code. Its C interface is in the existing `libwebcommon_rust`, so no new static library
  is linked.
- **C++**, `Web::StorageAPI::SiteDataRules` (`Libraries/LibWebCommon/StorageAPI/SiteDataPolicy.h`): a value that holds
  the Rust rules. Turning what a user typed into a site is done here, because it needs the URL parser and the public
  suffix list.
- **`WebView::CookieJar`** holds the rules of its session and applies them in `get_cookie()`, `set_cookie()` and
  `get_all_cookies_cookiestore()`. These are the three functions every page-visible cookie goes through, so HTTP
  requests, WebSocket handshakes, `document.cookie`, the Cookie Store API and workers are all covered by one hook.
  WebDriver's and DevTools' views of the jar are not filtered.
- **`WebView::Settings`** saves the rules under `siteData`, in the shape of `autoplay`. `Application` gives them to the
  cookie jar of the ordinary session and of the private session, at startup and when they change. Changing them also
  drops every document's cached `document.cookie`.
- **`about:settings`**: a Cookies row in the Permissions tab, with the shared exceptions dialog.

A private window uses the same rules as an ordinary one.

### Blocked storage

A context that is denied its cookies is denied storage too. Otherwise a site would keep in `localStorage` what the user
stopped it keeping in a cookie.

The hook is the one the Storage Standard has for it: step 3 of "obtain a storage key", "if the user has disabled
storage, then return failure". Every storage API that is kept by storage key starts there, and each already says what
a failure looks like to a page:

| API | Where storage is blocked |
|-----|--------------------------|
| `localStorage`, `sessionStorage` | the getter throws a `SecurityError` |
| `indexedDB.open()`, `deleteDatabase()` | throws a `SecurityError` |
| `indexedDB.databases()` | the promise is rejected with a `SecurityError` |
| `navigator.storage.estimate()`, `persist()`, `persisted()` | the promise is rejected with a `TypeError` |
| `navigator.serviceWorker.register()`, `getRegistration()`, `getRegistrations()` | the promise is rejected with a `TypeError` |

This is what Firefox and Chrome do, and what the fork's owner chose over storage that works but keeps nothing.

The decision is `SiteDataRules::storage_access()`, which is asked with the top-level origin, the origin of the context
and whether the context has an ancestor of another site. It is made in two places:

- **In the page's process**, `Web::StorageAPI::SiteDataSettings` (`Libraries/LibWeb/StorageAPI/SiteDataSettings.h`)
  holds a copy of the rules of the process's browsing session, and `obtain_a_storage_key()` asks it. IndexedDB is kept
  inside the page's process, so this is the only place that can decide for it. Workers are threads of the process and
  ask the same copy. The browser process sends the rules when it starts a process whose session has rules that are not
  the default (`Application::create_web_content_client()`), and to every process of a session when the session's rules
  change (`CookieJar::set_site_data_rules()`, since the session's cookie jar is where its rules are held).
- **In the browser process**, `WebContentPage::canonical_storage_key()` asks the rules of the session before it names
  the storage of an environment. `localStorage`, `sessionStorage` and the usage `navigator.storage.estimate()` reports
  are kept there, so a page's process is not taken at its word for them.

Not everything a site can keep is behind the storage key:

- The Cache API keeps an "ephemeral name to cache map" in its `CacheStorage` object upstream, so nothing it stores
  outlives the document, and it is not blocked.
- `BroadcastChannel`, shared workers and blob URLs obtain a storage key "for non-storage purposes", which the standard
  does not let the user's choice fail. They keep nothing on disk. Partitioning is what separates them.
- A document that already holds a `Storage` object, or an open database, keeps using it after its site is blocked. The
  rules are asked when storage is obtained, so a change applies to documents loaded after it.
- The HTTP cache is keyed by the network isolation key and is not part of this policy.

### Storage partitioning (not built)

The plan is to give `Web::StorageAPI::StorageKey` the top-level site for third-party contexts, as the Storage
Partitioning proposal describes, so that every storage API that is keyed by it is partitioned at once.
`storage_access()` then answers `Partitioned` for a third party that may use storage, where it answers `FirstParty`
today. This is a setting that is off in the feature series and turned on by the fork defaults series, so that the
feature keeps upstream's behavior.

This cannot be done in the browser process alone, the way cookies are. `localStorage` and `sessionStorage` do go
through the browser process (`WebContentPage::canonical_storage_key()`), but a renderer delivers `storage` events
between its own documents by comparing origins, so two partitions of one origin in one renderer would hear each other.
IndexedDB, the Cache API and `BroadcastChannel` are keyed inside the renderer. The storage key itself has to change,
which touches upstream files in LibWeb widely and is its own series.

### Clearing a site's data when its last tab closes (not built)

An exception can also say "keep until I close the site". When the last top-level document of the site in a session goes
away, the browser deletes the site's first-party cookies, the cookies partitioned under it, and its storage. This
needs storage keyed by top-level site to find what to delete, so it follows storage partitioning.

## Tests

- Rust unit tests in the crate: the decision tables for cookies and for storage, site matching, exceptions.
- `Tests/LibWebCommon/TestSiteDataPolicy.cpp`: what a user may type as a site, the rules through the C interface, and
  how origins are told apart as first and third parties for storage.
- `Tests/LibWebView/TestCookieJar.cpp`: each policy against first-party, embedded, nested and context-free requests,
  exceptions, and that blocking does not delete.
- `Tests/LibWebView/TestSiteDataSettings.cpp`: saving, loading, damaged settings files and change notifications.
- `Tests/LibWeb/Text/input/site-data-policy-decides-which-cookies-a-site-keeps.html`: real pages with cross-site frames
  over HTTPS, for HTTP cookies and `document.cookie`.
- `Tests/LibWeb/Text/input/site-data-policy-decides-which-sites-may-use-storage.html`: real pages with cross-site
  frames, for `localStorage`, `sessionStorage`, IndexedDB in a document and in a worker, and `navigator.storage`,
  under each policy, and that blocking deletes nothing.
- `Tests/LibWebView/test-webdriver-cookie-settings.py`: a running browser, the settings page, and a restart.
- Upstream already imports the WPT `cookies/samesite` and `cookiestore` suites, which run with the default policy and
  so check that it changes nothing.

## Decisions

The fork's owner decided these on 2026-11-28 (issue #5).

1. **What an exception is for.** The top-level site, as for JavaScript. Not the site the cookies belong to.
2. **Third parties under `allow`.** Partitioned cookies, as upstream does. There is no unpartitioned mode.
3. **Blocked storage.** The APIs throw a `SecurityError`, as the standard says. They do not pretend to work.
4. **Storage partitioning and upstream's default.** A setting that is off in the feature series and turned on by the
   fork defaults series.
5. **Private windows.** The same rules as ordinary windows.
