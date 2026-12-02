const containersNotSaved = document.querySelector("#containers-not-saved");
const containersEmpty = document.querySelector("#containers-empty");
const containerAddRow = document.querySelector("#container-add-row");
const containerAdd = document.querySelector("#container-add");

const containerDialog = document.querySelector("#container-dialog");
const containerDialogTitle = document.querySelector("#container-dialog-title");
const containerClose = document.querySelector("#container-close");
const containerName = document.querySelector("#container-name");
const containerColors = document.querySelector("#container-colors");
const containerIcons = document.querySelector("#container-icons");
const containerError = document.querySelector("#container-error");
const containerSave = document.querySelector("#container-save");
const containerRemoveSection = document.querySelector("#container-remove-section");
const containerRemove = document.querySelector("#container-remove");
const containerRemoveConfirmation = document.querySelector("#container-remove-confirmation");
const containerRemoveConfirm = document.querySelector("#container-remove-confirm");

// How each of the colors a container can have is drawn on this page.
const COLORS = {
    blue: "#37adff",
    turquoise: "#00c79a",
    green: "#51cd00",
    yellow: "#ffcb00",
    orange: "#ff9f00",
    red: "#ff613d",
    pink: "#ff4bda",
    purple: "#af51f5",
};
const UNKNOWN_COLOR = "#8e8e93";

// The drawing of each icon a container can have, on a 24 by 24 grid.
const ICONS = {
    circle: '<circle cx="12" cy="12" r="7" fill="currentColor" stroke="none" />',
    person: '<circle cx="12" cy="8" r="4" /><path d="M4 21c0-4.4 3.6-8 8-8s8 3.6 8 8" />',
    briefcase:
        '<rect x="3" y="7" width="18" height="13" rx="2" /><path d="M9 7V5a2 2 0 0 1 2-2h2a2 2 0 0 1 2 2v2M3 13h18" />',
    money: '<circle cx="12" cy="12" r="9" /><path d="M15 9.5C14.5 8.3 13.4 7.5 12 7.5c-1.7 0-3 1-3 2.25S10.3 12 12 12s3 1 3 2.25-1.3 2.25-3 2.25c-1.4 0-2.5-.8-3-2M12 5.5v2M12 16.5v2" />',
    cart: '<path d="M3 4h2l2.5 11h10l2.5-8H6.4" /><circle cx="9" cy="19" r="1.5" /><circle cx="17" cy="19" r="1.5" />',
    gift: '<rect x="3" y="8" width="18" height="4" /><path d="M5 12v9h14v-9M12 8v13M12 8C10.5 4 6 4 7 7c.5 1.5 3 1 5 1zM12 8c1.5-4 6-4 5-1-.5 1.5-3 1-5 1z" />',
    heart: '<path d="M12 20s-7-4.5-7-10a4 4 0 0 1 7-2.6A4 4 0 0 1 19 10c0 5.5-7 10-7 10z" />',
    star: '<path d="M12 3l2.7 5.6 6.1.9-4.4 4.3 1 6.1L12 17l-5.4 2.9 1-6.1L3.2 9.5l6.1-.9z" />',
};

let CONTAINERS = { list: [], colors: [], icons: [], maximumNameLength: 32, maximumCount: 64, saved: true };

// The container the dialog is editing, or null while it is adding one.
let editedContainerId = null;

function titleOf(name) {
    return name.charAt(0).toUpperCase() + name.slice(1);
}

function iconSVG(icon) {
    return `<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2" stroke-linecap="round" stroke-linejoin="round" aria-hidden="true">${ICONS[icon] || ICONS.circle}</svg>`;
}

function renderContainers() {
    document.querySelectorAll(".container-row").forEach(row => row.remove());

    const list = CONTAINERS.list || [];
    containersEmpty.classList.toggle("hidden", list.length !== 0);
    containersNotSaved.classList.toggle("hidden", CONTAINERS.saved !== false);
    containerAdd.disabled = list.length >= CONTAINERS.maximumCount;

    list.forEach(container => {
        const badge = document.createElement("span");
        badge.className = "container-badge";
        badge.style.color = COLORS[container.color] || UNKNOWN_COLOR;
        badge.innerHTML = iconSVG(container.icon);

        const name = document.createElement("span");
        name.className = "container-name";
        name.textContent = container.name;

        const label = document.createElement("span");
        label.className = "container-label";
        label.appendChild(badge);
        label.appendChild(name);

        const edit = document.createElement("button");
        edit.className = "secondary-button";
        edit.textContent = "Edit…";
        edit.setAttribute("aria-label", `Edit ${container.name}`);
        edit.addEventListener("click", () => showContainerDialog(container));

        const row = document.createElement("div");
        row.className = "card-group inline-container control-row container-row";
        row.dataset.containerId = container.id;
        row.dataset.color = container.color;
        row.dataset.icon = container.icon;
        row.appendChild(label);
        row.appendChild(edit);

        containerAddRow.before(row);
    });

    // A container that is being edited may have been removed from somewhere else.
    if (
        containerDialog.open &&
        editedContainerId !== null &&
        !list.some(container => container.id === editedContainerId)
    ) {
        containerDialog.close();
    }
}

function renderChoices(group, name, values, chosen, render) {
    group.replaceChildren();

    values.forEach(value => {
        const input = document.createElement("input");
        input.type = "radio";
        input.name = name;
        input.value = value;
        input.checked = value === chosen;
        input.setAttribute("aria-label", titleOf(value));

        const label = document.createElement("label");
        label.title = titleOf(value);
        render(label, value);
        label.appendChild(input);

        group.appendChild(label);
    });
}

function chosenValue(group) {
    return group.querySelector("input:checked")?.value;
}

function showContainerError(message) {
    containerError.textContent = message;
    containerError.classList.toggle("hidden", !message);
}

function showContainerDialog(container) {
    editedContainerId = container ? container.id : null;

    containerDialogTitle.textContent = container ? "Edit container" : "Add container";
    containerSave.textContent = container ? "Save" : "Add container";

    containerName.value = container ? container.name : "";
    containerName.maxLength = CONTAINERS.maximumNameLength;
    containerName.classList.remove("error");

    // A new container starts with the first color that no container has yet, so that they are easy to tell apart.
    const colors = CONTAINERS.colors || [];
    const usedColors = (CONTAINERS.list || []).map(other => other.color);
    const color = container ? container.color : colors.find(candidate => !usedColors.includes(candidate)) || colors[0];
    renderChoices(containerColors, "container-color", colors, color, (label, value) => {
        label.className = "color-swatch";
        label.style.setProperty("--swatch", COLORS[value] || UNKNOWN_COLOR);
    });

    const icons = CONTAINERS.icons || [];
    renderChoices(containerIcons, "container-icon", icons, container ? container.icon : icons[0], (label, value) => {
        label.className = "container-icon-choice";
        label.innerHTML = iconSVG(value);
    });

    containerRemoveSection.classList.toggle("hidden", !container);
    containerRemove.classList.remove("hidden");
    containerRemoveConfirmation.classList.add("hidden");

    showContainerError("");

    if (!containerDialog.open) {
        setTimeout(() => containerName.focus());
        containerDialog.showModal();
    }
}

function saveContainer() {
    const name = containerName.value.trim();
    const color = chosenValue(containerColors);
    const icon = chosenValue(containerIcons);

    containerName.classList.toggle("error", name.length === 0);
    if (name.length === 0 || !color || !icon) {
        return;
    }

    if (editedContainerId === null) {
        ladybird.sendMessage("addContainer", { name, color, icon });
    } else {
        ladybird.sendMessage("updateContainer", { id: editedContainerId, name, color, icon });
    }
}

function containerResult(result) {
    if (!containerDialog.open) {
        return;
    }

    if (result.error) {
        showContainerError(result.error);
        containerName.classList.toggle("error", result.operation !== "remove");
        return;
    }

    containerDialog.close();
}

containerAdd.addEventListener("click", () => showContainerDialog(null));
containerSave.addEventListener("click", saveContainer);
containerClose.addEventListener("click", () => containerDialog.close());

containerName.addEventListener("keydown", event => {
    if (event.key === "Enter") saveContainer();
});

// Removing a container cannot be undone, so it takes a second click that says what will be lost.
containerRemove.addEventListener("click", () => {
    containerRemove.classList.add("hidden");
    containerRemoveConfirmation.classList.remove("hidden");
});

containerRemoveConfirm.addEventListener("click", () => {
    if (editedContainerId !== null) {
        ladybird.sendMessage("removeContainer", { id: editedContainerId });
    }
});

document.addEventListener("WebUIMessage", event => {
    if (event.detail.name === "loadSettings") {
        if (!Object.hasOwn(event.detail.data, "containers")) {
            return;
        }

        CONTAINERS = event.detail.data.containers || CONTAINERS;
        renderContainers();
    } else if (event.detail.name === "containerResult") {
        containerResult(event.detail.data);
    }
});
