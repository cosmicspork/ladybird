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

A container also has a name and a color, which only exist to let the user tell containers apart. Names are at most 32
code points, hold no control characters, and are unique. The color is one of eight fixed colors, so that every UI can
draw them and none of them is hard to tell from another. There can be at most 64 containers.

### The container store

`WebView::ContainerStore` (`Libraries/LibWebView/ContainerStore.h`) holds the list of containers and the sites that
are assigned to them. It is saved as `Containers.json` in the profile's configuration directory:

```json
{
    "version": 1,
    "nextId": 3,
    "containers": [
        { "id": 1, "name": "Work", "color": "blue" },
        { "id": 2, "name": "Shopping", "color": "orange" }
    ],
    "siteAssignments": [
        { "site": "intranet.example", "container": 1 }
    ]
}
```

The file is written whenever the store changes. A file that cannot be understood is never overwritten and is never
taken to mean that there are no containers: the store then starts empty, refuses to save, and reports that it does not
know every container, which keeps the browser from deleting the data of containers it merely failed to read. Entries
that are wrong on their own (an id of 0, a duplicate, an unknown color, an assignment to a container that does not
exist) are dropped one at a time.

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

Removing a container takes it out of the store at once, together with its site assignments. If no session was made
for it in this run, its directories are deleted at once. Otherwise processes still hold its files open, and the data
is deleted at the next start, when the browser removes every `Containers/<id>` directory whose id the store does not
hold. That sweep is skipped when the store does not know every container.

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

The rules and their storage exist. Nothing asks them at navigation time yet, see below.

## Tests

- The Rust crate has unit tests for parsing sites, for precedence and for the decision table. They run in CI through
  `test_rust_crate`.
- `Tests/LibWebCommon/TestContainerSiteAssignments.cpp` covers the C++ side of the same rules.
- `Tests/LibWebView/TestContainerStore.cpp` covers names, colors, ids that are never reused, saving and loading, and
  files that are damaged in each of the ways described above.
- `Tests/LibWebView/TestContainerSessions.cpp` loads the same origin in tabs of two containers and in a tab of none
  and checks that cookies, local storage, shared workers and `BroadcastChannel` are not shared, that each
  container has an HTTP cache directory of its own, that a tab opened by a page stays in the container, that a
  container finds its data again after a restart, and that removing a container deletes its data.

## What is not done yet

- The Qt UI: a color and a name on the tab, "new tab in container", and telling the UI which container a view is in.
- Asking the site assignment rules when a tab navigates, and moving the navigation to a tab in the right container.
- A page in `about:settings` to add, rename, recolor and remove containers and to assign sites.
- Restoring the container of each tab when a session is restored.
- A proxy per container. This waits for the proxy settings of issue #3.
- Downloads in a container are not listed again after a restart, because the list does not record a container yet.
- A notification that opens a tab opens it in no container.
- The limit on worker processes is counted for ordinary and private sessions, not per container.
- "Clear browsing data" covers the containers that were used in this run, not the ones that only have data on disk.
- The permission lists in `about:settings` show the decisions of the tabs that are in no container.
- Tor stream isolation per container (issue #7) can hang off the same session.
