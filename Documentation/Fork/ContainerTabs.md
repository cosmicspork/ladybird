# Container tabs

Status: design, awaiting review. Tracked in the fork's issue #6.

## Problem

A site that is open in two tabs sees the same cookies, the same storage and the same cached responses in both, so a
user cannot be signed in to one site with two accounts, and cannot keep what one site learns about them away from the
tabs they use for something else. A private window helps for one sitting only: it forgets everything when it closes.

A container is a named, long-lived compartment. A tab is opened in at most one container, and the pages of that tab
only ever see the site data of that container. Two containers share nothing, and neither shares anything with the tabs
that are in no container.

## What upstream already does

Checked against the fork's `master` on 2026-11-29.

- `WebView::BrowsingSession` owns everything a page can use to recognise the user: the cookie jar, the storage jar
  (local storage), the blob URL store, the HSTS store and the permission manager. There are
  two of them, one for ordinary windows and one for private windows.
- `RequestServerManager` keeps RequestServer processes apart per session and per top-level site, and gives each site
  of the ordinary session a disk cache directory of its own.
- Shared workers, image decoders and WebContent processes are already keyed by the session they serve. IndexedDB
  databases are kept inside a WebContent process, so they are never shared between sessions either.
- A view tells the Hub whether it is private when it is made, and can never change that afterwards.

So a container is a third kind of browsing session, and most of the isolation follows from handing each container a
session of its own. What upstream lacks is a way to have more than two sessions, a place to keep the data of each on
disk, and a place to remember which containers exist.

## Design

### Identity

A container is identified by a `ContainerId`, an unsigned 32-bit number that is never 0. Ids are handed out in
sequence and are never used again, not even after the container that had one is removed: the id names a directory on
disk, and a new container must never find the data of an old one.

A container also has a name, a color and an icon, which only exist to let the user tell containers apart. Names are at
most 32 code points, hold no control characters, and are unique. The color is one of eight fixed colors (blue,
turquoise, green, yellow, orange, red, pink, purple), so that every UI can draw them and none of them is hard to tell
from another. The icon is one of eight fixed icons (circle, person, briefcase, money, cart, gift, heart, star), for
the same reason: the store only knows their names, and each UI draws them its own way. There can be at most 64
containers.

### The container store

`WebView::ContainerStore` (`Libraries/LibWebView/ContainerStore.h`) holds the list of containers and the sites that
are assigned to them. It is saved as `Containers.json` in the profile's configuration directory:

```json
{
    "version": 1,
    "nextId": 3,
    "containers": [
        { "id": 1, "name": "Work", "color": "blue", "icon": "briefcase" },
        { "id": 2, "name": "Shopping", "color": "orange", "icon": "cart" }
    ],
    "siteAssignments": [
        { "site": "intranet.example", "container": 1 }
    ]
}
```

The file is written whenever the store changes. A file that cannot be understood is never overwritten and is never
taken to mean that there are no containers: the store then starts empty, refuses to save, and reports that it does not
know every container, which keeps the browser from deleting the data of containers it merely failed to read. Entries
that are wrong on their own (an id of 0, a duplicate, an assignment to a container that does not exist) are dropped
one at a time. A container with a color or an icon that this version does not know keeps its place and gets the first
color or the plainest icon, and so does a container that was saved before containers had icons.

### Sessions and where their data lives

`WebView::ContainerSessions` (`Libraries/LibWebView/ContainerSessions.h`) makes the browsing session of a container
the first time a view asks for it, and keeps it until the browser exits. The data of container `<id>` lives in

| What | Where |
| --- | --- |
| Cookies, storage, HSTS policies | `<profile data>/Containers/<id>/Ladybird.db` |
| Permission decisions | `<profile config>/Containers/<id>/Permissions.json` |
| HTTP disk cache | `<cache>/RequestServer/Containers/<id>/Sites/<site>` |

The cache directories of a container are named the same way as those of the ordinary session, with the same keyed
hash of the site, but under the container's own directory, so the same site in two containers never reads a response
that the other stored. The RequestServer of a container that serves no particular site has no disk cache at all.

Permission defaults ("always ask", "always block") are the user's global settings and apply to every container. The
decisions for single sites are per container.

A view that asks for a container the store does not hold, or for any container while the store cannot save, gets a
session that keeps everything in memory and forgets it on exit. This is the safe answer to a stale id: nothing is
written under an id that might later belong to another container.

Private views are never in a container. A private window with a container id is refused when the view is made.

### Views

A view is made in a container or in none, and that never changes, in the same way as its private state. The id travels
with the request to make the view (`NewViewRequest` in `Services/Hub/HubServer.ipc`). A view that a page opens
(`window.open()`, a link with a target, a child view) is in the container of the view that opened it. A new blank tab
that merely copies the state of the active tab is in no container: only a deliberate choice puts a tab in one.

Everything that is reached through the session follows without further work: WebContent processes are not shared
between sessions, cookies, storage and blob URLs come from the session, and so do the RequestServer processes. Two
things needed work of their own:

- `BroadcastChannel` messages were delivered to every page of the same storage key. They are now only delivered
  within the session of the sender.
- A download carries the container of the view that started it, so that its request is sent with that container's
  cookies and through that container's RequestServer.

### Removing a container

Removing a container takes it out of the store at once, together with its site assignments, and closes its tabs
(`Application::remove_container()`). The pages of those tabs are not asked whether they mind: the user is asked
instead, before the container is removed.

If no session was made for the container in this run, its directories are deleted at once. Otherwise its processes
still hold its files open, so what the files hold is erased at once instead: the cookies, the storage, the HSTS
policies, the permission decisions and the HTTP caches. The emptied files are deleted at the next start, when the
browser removes every `Containers/<id>` directory whose id the store does not hold. That sweep is skipped when the
store does not know every container.

A page that is in the middle of closing can still store something after the erasing. That is deleted with the
directories at the next start, and no tab can read it before then, because nothing opens a tab in a container the
store does not hold.

### Clearing browsing data

"Clear browsing data" clears the tabs that are in no container and every container, including the containers that no
tab has used in this run. The session of each container is made before the sizes are counted and before anything is
cleared, which opens its database. The HTTP caches of containers without a running RequestServer are cleared as
directories, in the same way as those of the ordinary session's sites.

### The settings page

`about:settings` has a Containers section (`Base/res/ladybird/about-pages/settings/containers.js`). It lists the
containers and lets the user add one, rename it, give it another color or icon, and remove it. Removing takes a second
click on a button that says that the tabs close and the site data is deleted.

`SettingsUI` sends the containers with the other settings, under `containers`, along with the colors and icons there
are and the limits on names and on the number of containers. It observes the store, so every open settings page
follows a change, whatever made it. The page asks for changes with `addContainer`, `updateContainer` and
`removeContainer`, and hears back in `containerResult` whether the change was made, with the store's sentence for the
user when it was not.

Below the containers, the section lists the sites that always open in a container, each with its container and a
button that unassigns it, and a row that assigns a site: what the user typed (a host name or a whole address) and one
of the containers. The list is only shown while there is a container. The page asks with `assignContainerSite` and
`unassignContainerSite`, and `containerResult` carries the store's sentence when what was typed names no site.
Assigning a site that is already assigned moves it to the other container.

When the file of the containers could not be understood, the page says that the containers it shows will not be
saved.

### Assigning sites to containers

The user can say that a site always opens in a certain container. The rules that decide this are written in Rust
(`Libraries/LibWebCommon/ContainerRules/Rust`), and C++ reaches them through
`WebView::ContainerSiteAssignments` (`Libraries/LibWebCommon/WebView/ContainerSiteAssignments.h`).

- A site is a host name. It covers that host and every subdomain of it. An IP address covers only itself.
- A public suffix (`com`, `co.uk`) cannot be assigned.
- When several assigned sites cover a host, the longest one wins, so `mail.example.com` can be in another container
  than `example.com`.
- Only `http` and `https` URLs have a site.
- A navigation to an assigned site from a tab that is not in that site's container is to be opened in that container
  instead. A navigation to a site that is not assigned stays where it is, in whatever container the tab is in.
- Private windows never leave private browsing: the rules do not apply there.

### Opening an assigned site in its container

A tab never changes its container, so a page that belongs in another container gets a new tab of that container, and
the tab that was asked for it does not load it. `ViewImplementation::open_in_assigned_container_instead()` does this.
It is asked in two places, both before anything is requested from the site:

- when the browser itself starts a navigation in a tab (`ViewImplementation::load()`): an address typed in the location
  bar, a bookmark, a link opened in a new tab, a URL from the command line;
- when a page asks for a navigation of a tab, its own (`WebContentPage::did_request_navigation_start()`) or one that
  another process hosts (`WebContentPage::did_request_navigation_of_navigable()`): a link, a form, a script, and the
  first page of a tab that `window.open()` or a link with a target opened. A frame is not asked about: it is in the
  container of the tab it is part of.

The new tab is opened next to the tab that was asked, and is activated. It asks for the address only, as if the user
had typed it there. What the navigation carried besides stays behind in the container it came from: the page that
asked for it (so no `Referer` crosses containers), and the fields of a posted form.

The tab that was asked stays on the page it was showing. If it has shown nothing yet, because it was only opened for
this page, it closes instead of staying behind empty. That is a tab whose document is still the first `about:blank`,
or one that shows the new tab page and has nothing to go back to.

Where the browser has no way to open a tab, the page loads where it was asked for: a headless run that shows one page
(`--headless` with a URL), and a Hub without a UI. A navigation that WebDriver commands is not moved either, because
the command waits for that tab to finish loading.

In the Hub, `Application::open_blank_new_tab_in_container()` makes the view of the new tab in the container and tells
the UI to show it in a tab next to its source, with the message that already shows a view the Hub made
(`app_open_view_in_new_tab`). The UI needs no knowledge of containers for this.

## Tests

- The Rust crate has unit tests for parsing sites, for precedence and for the decision table. They run in CI through
  `test_rust_crate`.
- `Tests/LibWebCommon/TestContainerSiteAssignments.cpp` covers the C++ side of the same rules.
- `Tests/LibWebView/TestContainerStore.cpp` covers names, colors, icons, ids that are never reused, saving and
  loading, files from before containers had icons, and files that are damaged in each of the ways described above.
- `Tests/LibWebView/TestContainerSessions.cpp` loads the same origin in tabs of two containers and in a tab of none
  and checks that cookies, local storage, shared workers and `BroadcastChannel` are not shared, that each
  container has an HTTP cache directory of its own, that a tab opened by a page stays in the container, that a
  container finds its data again after a restart, that removing a container closes its tabs, leaves the tabs of
  other containers alone and deletes or erases its data, and that clearing browsing data reaches containers that no
  tab has used since the start.
  It also assigns the test site to a container and checks that a tab of no container, a tab of another container (by
  script) and a new tab each hand the page to a new tab of that container, which finds the container's cookies and
  storage; that the tab that was asked keeps its page, or closes when it had shown nothing; that a tab of the
  container itself and a private tab load the page themselves; that a tab opened by `window.open()` or by "open in
  new tab" ends up in the container; and that unassigning the site ends all of this.
- `Tests/LibWebView/test-webdriver-container-settings.py` drives the Containers section of `about:settings`: it adds,
  changes and removes containers, checks the names that are refused, and checks `Containers.json` and a restart. It
  assigns, moves and unassigns sites, checks what is refused as a site, and checks that the sites of a removed
  container go with it.

## What is not done yet

- The Qt UI: a color, an icon and a name on the tab, "new tab in container", and telling the UI which container a view
  is in.
- A redirect to an assigned site is followed in the tab it started in. The process that fetches a page follows its
  redirects itself, so the rules are only asked about the address a navigation starts with. Until each redirect is
  checked too, a site can be reached outside its container through a link that redirects to it.
- Going back or forward, reloading, and restoring a closed tab show a page in the tab it was in, also when its site
  was assigned to a container since.
- Restoring the container of each tab when a session is restored.
- Downloads in a container are not listed again after a restart, because the list does not record a container yet.
- A notification that opens a tab opens it in no container.
- The limit on worker processes is counted for ordinary and private sessions, not per container.
- The permission lists in `about:settings` show the decisions of the tabs that are in no container.
- Tor stream isolation per container (issue #7) can hang off the same session.
