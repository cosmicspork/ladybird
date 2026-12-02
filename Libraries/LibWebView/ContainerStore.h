/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <AK/ByteString.h>
#include <AK/Error.h>
#include <AK/Format.h>
#include <AK/Noncopyable.h>
#include <AK/NonnullOwnPtr.h>
#include <AK/Optional.h>
#include <AK/Span.h>
#include <AK/String.h>
#include <AK/StringView.h>
#include <AK/Vector.h>
#include <AK/Weakable.h>
#include <LibWebCommon/WebView/ContainerSiteAssignments.h>
#include <LibWebView/Export.h>
#include <LibWebView/Forward.h>

namespace WebView {

// The color a container's tabs are marked with. The UI decides how each one looks.
enum class ContainerColor : u8 {
    Blue,
    Turquoise,
    Green,
    Yellow,
    Orange,
    Red,
    Pink,
    Purple,
};

WEBVIEW_API ReadonlySpan<ContainerColor> all_container_colors();

// The names the colors are saved under.
WEBVIEW_API Optional<ContainerColor> container_color_from_string(StringView);
WEBVIEW_API StringView container_color_to_string(ContainerColor);

// The picture a container's tabs are marked with, next to their color. The UI decides how each one is drawn.
enum class ContainerIcon : u8 {
    Circle,
    Person,
    Briefcase,
    Money,
    Cart,
    Gift,
    Heart,
    Star,
};

WEBVIEW_API ReadonlySpan<ContainerIcon> all_container_icons();

// The names the icons are saved under.
WEBVIEW_API Optional<ContainerIcon> container_icon_from_string(StringView);
WEBVIEW_API StringView container_icon_to_string(ContainerIcon);

// A set of tabs that keep their cookies and other site data apart from every other tab, under a name the user chose.
struct Container {
    ContainerId id { 0 };
    String name;
    ContainerColor color { ContainerColor::Blue };
    // NB: This is also the icon of a container that was saved before containers had icons.
    ContainerIcon icon { ContainerIcon::Circle };

    bool operator==(Container const&) const = default;
};

class WEBVIEW_API ContainerStoreObserver {
public:
    virtual ~ContainerStoreObserver() = default;

    // A container was added, renamed, recolored, given another icon or removed, or a site was assigned or unassigned.
    virtual void containers_changed() = 0;
};

// The containers the user made, and the sites they assigned to them. Both persist in a file of the profile.
//
// The store knows the containers by name only. The site data of each one belongs to its browsing session, which
// Application makes when a tab first needs it.
class WEBVIEW_API ContainerStore : public Weakable<ContainerStore> {
    AK_MAKE_NONCOPYABLE(ContainerStore);
    AK_MAKE_NONMOVABLE(ContainerStore);

public:
    AK_ALLOC_WITH_KMALLOC;

    // How long a container's name may be, in code points.
    static constexpr size_t maximum_name_length = 32;
    static constexpr size_t maximum_container_count = 64;

    static NonnullOwnPtr<ContainerStore> create(ByteString persistence_path);
    // A store that saves nothing, for a run that keeps nothing on disk.
    static NonnullOwnPtr<ContainerStore> create();

    // Whether changes are saved. They are not if the store was created to save nothing, or if the file could not be
    // understood, such as one a newer version wrote. What that file holds is then left as it is.
    bool is_persistent() const { return m_persistence_path.has_value(); }

    // Whether the file of the store, if it has one, was read or did not exist yet. The site data of the containers is
    // only known to belong to nobody when this is true and the store does not hold their container.
    bool knows_every_container() const { return m_knows_every_container; }

    // The containers, in the order they were added.
    ReadonlySpan<Container> containers() const { return m_containers; }
    Optional<Container const&> find(ContainerId) const;
    bool contains(ContainerId id) const { return find(id).has_value(); }

    // The name as it would be saved, or nothing for one that no container may have: it is empty, too long or has a
    // control character in it.
    static Optional<String> normalize_name(StringView);

    // NB: The errors are sentences for the user.
    ErrorOr<Container> add(StringView name, ContainerColor, ContainerIcon = ContainerIcon::Circle);
    ErrorOr<void> rename(ContainerId, StringView name);
    ErrorOr<void> set_color(ContainerId, ContainerColor);
    ErrorOr<void> set_icon(ContainerId, ContainerIcon);
    // Removes the container and unassigns its sites.
    ErrorOr<void> remove(ContainerId);

    ContainerSiteAssignments const& site_assignments() const { return m_site_assignments; }
    // Assigns the site that the text names, and returns the site as it is saved.
    ErrorOr<String> assign_site(StringView site, ContainerId);
    // Returns whether the site was assigned.
    bool unassign_site(StringView site);

    void register_observer(ContainerStoreObserver&);
    void unregister_observer(ContainerStoreObserver&);

private:
    explicit ContainerStore(Optional<ByteString> persistence_path);

    Container* find_mutable(ContainerId);
    bool name_is_taken(StringView name, Optional<ContainerId> except) const;

    void load();
    void persist() const;
    void did_change();

    Optional<ByteString> m_persistence_path;
    bool m_knows_every_container { true };

    Vector<Container> m_containers;
    ContainerSiteAssignments m_site_assignments;
    ContainerId m_next_id { 1 };

    Vector<ContainerStoreObserver*> m_observers;
};

}

namespace AK {

template<>
struct Formatter<WebView::ContainerColor> : Formatter<StringView> {
    ErrorOr<void> format(FormatBuilder& builder, WebView::ContainerColor color)
    {
        return Formatter<StringView>::format(builder, WebView::container_color_to_string(color));
    }
};

template<>
struct Formatter<WebView::ContainerIcon> : Formatter<StringView> {
    ErrorOr<void> format(FormatBuilder& builder, WebView::ContainerIcon icon)
    {
        return Formatter<StringView>::format(builder, WebView::container_icon_to_string(icon));
    }
};

template<>
struct Formatter<WebView::Container> : Formatter<FormatString> {
    ErrorOr<void> format(FormatBuilder& builder, WebView::Container const& container)
    {
        return Formatter<FormatString>::format(builder, "Container {} \"{}\" ({}, {})"sv, container.id, container.name, container.color, container.icon);
    }
};

}
