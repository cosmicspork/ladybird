/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <AK/Array.h>
#include <AK/CharacterTypes.h>
#include <AK/JsonArray.h>
#include <AK/JsonObject.h>
#include <AK/JsonValue.h>
#include <AK/NumericLimits.h>
#include <AK/StringBuilder.h>
#include <AK/Utf8View.h>
#include <LibFileSystem/FileSystem.h>
#include <LibWebView/ContainerStore.h>
#include <LibWebView/Utilities.h>

namespace WebView {

static constexpr i64 PERSISTENCE_VERSION = 1;

static constexpr Array CONTAINER_COLORS {
    ContainerColor::Blue,
    ContainerColor::Turquoise,
    ContainerColor::Green,
    ContainerColor::Yellow,
    ContainerColor::Orange,
    ContainerColor::Red,
    ContainerColor::Pink,
    ContainerColor::Purple,
};

ReadonlySpan<ContainerColor> all_container_colors()
{
    return CONTAINER_COLORS;
}

Optional<ContainerColor> container_color_from_string(StringView string)
{
    for (auto color : CONTAINER_COLORS) {
        if (container_color_to_string(color) == string)
            return color;
    }
    return {};
}

StringView container_color_to_string(ContainerColor color)
{
    switch (color) {
    case ContainerColor::Blue:
        return "blue"sv;
    case ContainerColor::Turquoise:
        return "turquoise"sv;
    case ContainerColor::Green:
        return "green"sv;
    case ContainerColor::Yellow:
        return "yellow"sv;
    case ContainerColor::Orange:
        return "orange"sv;
    case ContainerColor::Red:
        return "red"sv;
    case ContainerColor::Pink:
        return "pink"sv;
    case ContainerColor::Purple:
        return "purple"sv;
    }

    VERIFY_NOT_REACHED();
}

static constexpr Array CONTAINER_ICONS {
    ContainerIcon::Circle,
    ContainerIcon::Person,
    ContainerIcon::Briefcase,
    ContainerIcon::Money,
    ContainerIcon::Cart,
    ContainerIcon::Gift,
    ContainerIcon::Heart,
    ContainerIcon::Star,
};

ReadonlySpan<ContainerIcon> all_container_icons()
{
    return CONTAINER_ICONS;
}

Optional<ContainerIcon> container_icon_from_string(StringView string)
{
    for (auto icon : CONTAINER_ICONS) {
        if (container_icon_to_string(icon) == string)
            return icon;
    }
    return {};
}

StringView container_icon_to_string(ContainerIcon icon)
{
    switch (icon) {
    case ContainerIcon::Circle:
        return "circle"sv;
    case ContainerIcon::Person:
        return "person"sv;
    case ContainerIcon::Briefcase:
        return "briefcase"sv;
    case ContainerIcon::Money:
        return "money"sv;
    case ContainerIcon::Cart:
        return "cart"sv;
    case ContainerIcon::Gift:
        return "gift"sv;
    case ContainerIcon::Heart:
        return "heart"sv;
    case ContainerIcon::Star:
        return "star"sv;
    }

    VERIFY_NOT_REACHED();
}

NonnullOwnPtr<ContainerStore> ContainerStore::create(ByteString persistence_path)
{
    auto store = adopt_own(*new ContainerStore(move(persistence_path)));
    store->load();
    return store;
}

NonnullOwnPtr<ContainerStore> ContainerStore::create()
{
    return adopt_own(*new ContainerStore({}));
}

ContainerStore::ContainerStore(Optional<ByteString> persistence_path)
    : m_persistence_path(move(persistence_path))
{
}

Optional<Container const&> ContainerStore::find(ContainerId id) const
{
    for (auto const& container : m_containers) {
        if (container.id == id)
            return container;
    }
    return {};
}

Container* ContainerStore::find_mutable(ContainerId id)
{
    for (auto& container : m_containers) {
        if (container.id == id)
            return &container;
    }
    return nullptr;
}

Optional<String> ContainerStore::normalize_name(StringView name)
{
    Utf8View view { name };
    if (!view.validate())
        return {};

    // NB: Runs of white space become one space, so that two names cannot differ only in a way nobody can see.
    StringBuilder builder;
    size_t length = 0;
    bool pending_space = false;
    for (auto code_point : view) {
        auto is_space = is_ascii_space(code_point) || code_point == 0xA0;
        auto is_control = code_point < 0x20 || (code_point >= 0x7F && code_point <= 0x9F);
        if (is_control && !is_space)
            return {};
        if (is_space) {
            pending_space = length > 0;
            continue;
        }
        if (pending_space) {
            builder.append(' ');
            ++length;
            pending_space = false;
        }
        builder.append_code_point(code_point);
        ++length;
    }

    if (length == 0 || length > maximum_name_length)
        return {};
    return MUST(builder.to_string());
}

bool ContainerStore::name_is_taken(StringView name, Optional<ContainerId> except) const
{
    for (auto const& container : m_containers) {
        if ((!except.has_value() || container.id != *except) && container.name.equals_ignoring_ascii_case(name))
            return true;
    }
    return false;
}

ErrorOr<Container> ContainerStore::add(StringView name, ContainerColor color, ContainerIcon icon)
{
    auto normalized_name = normalize_name(name);
    if (!normalized_name.has_value())
        return Error::from_string_literal("A container needs a name of at most 32 characters.");
    if (name_is_taken(*normalized_name, {}))
        return Error::from_string_literal("Another container has this name already.");
    if (m_containers.size() >= maximum_container_count)
        return Error::from_string_literal("There cannot be more containers than this.");
    if (m_next_id == NumericLimits<ContainerId>::max())
        return Error::from_string_literal("There cannot be more containers than this.");

    Container container { .id = m_next_id++, .name = normalized_name.release_value(), .color = color, .icon = icon };
    m_containers.append(container);
    did_change();
    return container;
}

ErrorOr<void> ContainerStore::rename(ContainerId id, StringView name)
{
    auto* container = find_mutable(id);
    if (!container)
        return Error::from_string_literal("This container does not exist anymore.");

    auto normalized_name = normalize_name(name);
    if (!normalized_name.has_value())
        return Error::from_string_literal("A container needs a name of at most 32 characters.");
    if (name_is_taken(*normalized_name, id))
        return Error::from_string_literal("Another container has this name already.");
    if (container->name == *normalized_name)
        return {};

    container->name = normalized_name.release_value();
    did_change();
    return {};
}

ErrorOr<void> ContainerStore::set_color(ContainerId id, ContainerColor color)
{
    auto* container = find_mutable(id);
    if (!container)
        return Error::from_string_literal("This container does not exist anymore.");
    if (container->color == color)
        return {};

    container->color = color;
    did_change();
    return {};
}

ErrorOr<void> ContainerStore::set_icon(ContainerId id, ContainerIcon icon)
{
    auto* container = find_mutable(id);
    if (!container)
        return Error::from_string_literal("This container does not exist anymore.");
    if (container->icon == icon)
        return {};

    container->icon = icon;
    did_change();
    return {};
}

ErrorOr<void> ContainerStore::remove(ContainerId id)
{
    if (!contains(id))
        return Error::from_string_literal("This container does not exist anymore.");

    m_containers.remove_all_matching([&](auto const& container) { return container.id == id; });

    auto sites = m_site_assignments.sites();
    sites.remove_all_matching([&](auto const&, auto container) { return container == id; });
    m_site_assignments = ContainerSiteAssignments { move(sites) };

    did_change();
    return {};
}

ErrorOr<String> ContainerStore::assign_site(StringView site, ContainerId id)
{
    if (!contains(id))
        return Error::from_string_literal("This container does not exist anymore.");

    auto normalized_site = normalize_container_site(site);
    if (!normalized_site.has_value())
        return Error::from_string_literal("This is not the address of a site.");
    if (m_site_assignments.sites().get(*normalized_site) == id)
        return normalized_site.release_value();

    auto sites = m_site_assignments.sites();
    sites.set(*normalized_site, id);
    m_site_assignments = ContainerSiteAssignments { move(sites) };

    did_change();
    return normalized_site.release_value();
}

bool ContainerStore::unassign_site(StringView site)
{
    // NB: The site may be spelled as it was typed or as it is saved.
    auto normalized_site = normalize_container_site(site);
    auto sites = m_site_assignments.sites();
    if (!normalized_site.has_value() || !sites.remove(*normalized_site))
        return false;
    m_site_assignments = ContainerSiteAssignments { move(sites) };

    did_change();
    return true;
}

void ContainerStore::register_observer(ContainerStoreObserver& observer)
{
    m_observers.append(&observer);
}

void ContainerStore::unregister_observer(ContainerStoreObserver& observer)
{
    m_observers.remove_first_matching([&](auto* candidate) { return candidate == &observer; });
}

void ContainerStore::did_change()
{
    persist();

    auto observers = m_observers;
    for (auto* observer : observers)
        observer->containers_changed();
}

void ContainerStore::load()
{
    if (!m_persistence_path.has_value() || !FileSystem::exists(*m_persistence_path))
        return;

    // NB: A file that cannot be understood may still name containers, whose site data must not be taken for that of
    //     the containers made from here on, and must not be deleted for having no container either.
    auto leave_file_alone = [&](StringView reason) {
        warnln("Unable to load the containers from {}: {}. Containers will not be saved.", *m_persistence_path, reason);
        m_persistence_path.clear();
        m_knows_every_container = false;
    };

    auto json = read_json_file(*m_persistence_path);
    if (json.is_error()) {
        leave_file_alone(MUST(String::formatted("{}", json.error())));
        return;
    }
    if (json.value().get_integer<i64>("version"sv) != PERSISTENCE_VERSION) {
        leave_file_alone("It is of another version"sv);
        return;
    }

    ContainerId highest_id = 0;
    if (auto containers = json.value().get_array("containers"sv); containers.has_value()) {
        containers->for_each([&](JsonValue const& value) {
            if (!value.is_object() || m_containers.size() >= maximum_container_count)
                return;
            auto const& object = value.as_object();

            auto id = object.get_integer<ContainerId>("id"sv);
            auto name = object.get_string("name"sv).map([](auto const& name) { return normalize_name(name); });
            auto color = object.get_string("color"sv).map([](auto const& color) { return container_color_from_string(color); });
            auto icon = object.get_string("icon"sv).map([](auto const& icon) { return container_icon_from_string(icon); });
            if (!id.has_value() || *id == 0)
                return;
            highest_id = max(highest_id, *id);

            // NB: A container that is damaged keeps its ID to itself, so that its site data is not handed to another.
            if (contains(*id) || !name.has_value() || !name->has_value() || name_is_taken(**name, {}))
                return;
            // A color or an icon this version does not know is one a later version added. A container with no icon
            // was saved before containers had them.
            auto known_color = color.has_value() && color->has_value() ? **color : ContainerColor::Blue;
            auto known_icon = icon.has_value() && icon->has_value() ? **icon : ContainerIcon::Circle;
            m_containers.append({ .id = *id, .name = name->release_value(), .color = known_color, .icon = known_icon });
        });
    }

    auto next_id = json.value().get_integer<ContainerId>("nextId"sv).value_or(1);
    if (highest_id == NumericLimits<ContainerId>::max())
        m_next_id = highest_id;
    else
        m_next_id = max(next_id, highest_id + 1);

    OrderedHashMap<String, ContainerId> sites;
    if (auto assignments = json.value().get_array("siteAssignments"sv); assignments.has_value()) {
        assignments->for_each([&](JsonValue const& value) {
            if (!value.is_object())
                return;
            auto site = value.as_object().get_string("site"sv);
            auto container = value.as_object().get_integer<ContainerId>("container"sv);
            if (site.has_value() && container.has_value() && contains(*container))
                sites.set(*site, *container);
        });
    }
    m_site_assignments = ContainerSiteAssignments { move(sites) };
}

void ContainerStore::persist() const
{
    if (!m_persistence_path.has_value())
        return;

    JsonArray containers;
    for (auto const& container : m_containers) {
        JsonObject object;
        object.set("id"sv, container.id);
        object.set("name"sv, container.name);
        object.set("color"sv, MUST(String::from_utf8(container_color_to_string(container.color))));
        object.set("icon"sv, MUST(String::from_utf8(container_icon_to_string(container.icon))));
        containers.must_append(move(object));
    }

    JsonArray assignments;
    for (auto const& [site, container] : m_site_assignments.sites()) {
        JsonObject object;
        object.set("site"sv, site);
        object.set("container"sv, container);
        assignments.must_append(move(object));
    }

    JsonObject json;
    json.set("version"sv, PERSISTENCE_VERSION);
    json.set("nextId"sv, m_next_id);
    json.set("containers"sv, move(containers));
    json.set("siteAssignments"sv, move(assignments));

    if (auto result = write_json_file(*m_persistence_path, json); result.is_error())
        warnln("Unable to persist the containers: {}", result.error());
}

}
