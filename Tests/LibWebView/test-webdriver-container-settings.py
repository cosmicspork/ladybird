#!/usr/bin/env python3
#
# Copyright (c) 2026-present, the Ladybird developers.
#
# SPDX-License-Identifier: BSD-2-Clause

import argparse
import json
import runpy
import subprocess
import tempfile
import time

from contextlib import contextmanager
from pathlib import Path

helpers = runpy.run_path(str(Path(__file__).with_name("test-webdriver-delete-session.py")))


@contextmanager
def run_browser(webdriver_binary, directory):
    process, port = helpers["launch_webdriver"](webdriver_binary, "--headless", "--profile-path", str(directory))
    session = None
    try:
        session = helpers["create_session"](port)

        def command(path, body=None, method="POST"):
            status, payload, raw = helpers["request"](port, method, f"/session/{session}/{path}", body)
            assert status == 200, raw
            return payload["value"]

        def script(source, *args):
            return command("execute/sync", {"script": source, "args": list(args)})

        yield command, script
    finally:
        try:
            if session is not None:
                helpers["request"](port, "DELETE", f"/session/{session}")
        finally:
            process.terminate()
            try:
                process.wait(timeout=5)
            except subprocess.TimeoutExpired:
                process.kill()
                process.wait()


def wait_for_saved(path, condition):
    deadline = time.monotonic() + 5
    saved = None
    while True:
        # The browser rewrites the file in place, so a read may overlap a write and see part of it.
        try:
            saved = json.loads(path.read_text())
        except (OSError, ValueError):
            pass
        else:
            if condition(saved):
                return saved
        if time.monotonic() >= deadline:
            raise AssertionError(f"{path.name} never matched: {saved}")
        time.sleep(0.1)


def saved_containers(saved):
    return [(container["name"], container["color"], container.get("icon")) for container in saved["containers"]]


def run_test(webdriver_binary):
    with tempfile.TemporaryDirectory() as directory:
        config = Path(directory) / "config"
        config.mkdir()
        (config / "Settings.json").write_text(json.dumps({"firstRunComplete": True}))

        # A container that was saved before containers had icons.
        containers_file = config / "Containers.json"
        containers_file.write_text(
            json.dumps(
                {
                    "version": 1,
                    "nextId": 2,
                    "containers": [{"id": 1, "name": "Work", "color": "orange"}],
                    "siteAssignments": [],
                }
            )
        )

        def page_helpers(command, script):
            def wait_for_rows(expected, dialog_open=False):
                # Each row is the name, the color and the icon of a container, in the order they were added.
                return command(
                    "execute/async",
                    {
                        "script": """
                        const [expected, dialogOpen, done] = arguments;
                        const panel = document.querySelector('#tab-containers');
                        const dialog = document.querySelector('#container-dialog');
                        const read = () => Array.from(panel.querySelectorAll('.container-row'))
                            .map(row => [row.querySelector('.container-name').textContent, row.dataset.color, row.dataset.icon]);
                        const ready = () => dialog.open === dialogOpen
                            && JSON.stringify(read()) === JSON.stringify(expected);
                        if (ready()) return done(read());
                        const observer = new MutationObserver(() => {
                            if (!ready()) return;
                            observer.disconnect();
                            done(read());
                        });
                        observer.observe(document.body, { childList: true, subtree: true, attributes: true });
                    """,
                        "args": [expected, dialog_open],
                    },
                )

            def open_settings(expected):
                command("url", {"url": "about:settings#containers"})
                return wait_for_rows(expected)

            def fill_dialog(name, color, icon):
                script(
                    """
                    const [name, color, icon] = arguments;
                    document.querySelector('#container-name').value = name;
                    if (color) document.querySelector(`#container-colors input[value="${color}"]`).click();
                    if (icon) document.querySelector(`#container-icons input[value="${icon}"]`).click();
                    document.querySelector('#container-save').click();
                    """,
                    name,
                    color,
                    icon,
                )

            def wait_for_error():
                return command(
                    "execute/async",
                    {
                        "script": """
                        const done = arguments[0];
                        const error = document.querySelector('#container-error');
                        const ready = () => !error.classList.contains('hidden') && error.textContent.length !== 0;
                        if (ready()) return done(error.textContent);
                        const observer = new MutationObserver(() => {
                            if (!ready()) return;
                            observer.disconnect();
                            done(error.textContent);
                        });
                        observer.observe(error, { childList: true, attributes: true, characterData: true, subtree: true });
                    """,
                        "args": [],
                    },
                )

            def dialog_state():
                return script("""
                    const checked = id => document.querySelector(`${id} input:checked`)?.value ?? null;
                    const visible = id => !document.querySelector(id).classList.contains('hidden');
                    return {
                        open: document.querySelector('#container-dialog').open,
                        title: document.querySelector('#container-dialog-title').textContent,
                        name: document.querySelector('#container-name').value,
                        color: checked('#container-colors'),
                        icon: checked('#container-icons'),
                        colors: Array.from(document.querySelectorAll('#container-colors input'), input => input.value),
                        icons: Array.from(document.querySelectorAll('#container-icons input'), input => input.value),
                        canRemove: visible('#container-remove-section'),
                        confirmsRemoval: visible('#container-remove-confirmation'),
                    };
                """)

            def edit(name):
                script(
                    """
                    const row = Array.from(document.querySelectorAll('.container-row'))
                        .find(row => row.querySelector('.container-name').textContent === arguments[0]);
                    row.querySelector('button').click();
                    """,
                    name,
                )

            def wait_for_sites(expected, error=""):
                # Each row is a site and the container it always opens in, in the order they were assigned.
                return command(
                    "execute/async",
                    {
                        "script": """
                        const [expected, error, done] = arguments;
                        const panel = document.querySelector('#tab-containers');
                        const read = () => Array.from(panel.querySelectorAll('.container-site-row'))
                            .map(row => [row.dataset.site, row.querySelector('.container-name').textContent]);
                        const ready = () => JSON.stringify(read()) === JSON.stringify(expected)
                            && document.querySelector('#container-site-error').textContent === error;
                        if (ready()) return done(read());
                        const observer = new MutationObserver(() => {
                            if (!ready()) return;
                            observer.disconnect();
                            done(read());
                        });
                        observer.observe(document.body, { childList: true, subtree: true, attributes: true });
                    """,
                        "args": [expected, error],
                    },
                )

            def assign_site(site, container):
                script(
                    """
                    const [site, container] = arguments;
                    const input = document.querySelector('#container-site');
                    input.value = site;
                    input.dispatchEvent(new Event('input', { bubbles: true }));
                    const select = document.querySelector('#container-site-container');
                    select.value = Array.from(select.options).find(option => option.textContent === container).value;
                    document.querySelector('#container-site-add').click();
                    """,
                    site,
                    container,
                )

            def unassign_site(site):
                script(
                    """
                    const [site] = arguments;
                    Array.from(document.querySelectorAll('.container-site-row'))
                        .find(row => row.dataset.site === site)
                        .querySelector('button')
                        .click();
                    """,
                    site,
                )

            return (
                wait_for_rows,
                open_settings,
                fill_dialog,
                wait_for_error,
                dialog_state,
                edit,
                wait_for_sites,
                assign_site,
                unassign_site,
            )

        with run_browser(webdriver_binary, directory) as (command, script):
            (
                wait_for_rows,
                open_settings,
                fill_dialog,
                wait_for_error,
                dialog_state,
                edit,
                wait_for_sites,
                assign_site,
                unassign_site,
            ) = page_helpers(command, script)

            # The saved container is listed, with the icon a container has when none was saved for it.
            open_settings([["Work", "orange", "circle"]])
            assert script("return document.querySelector('#tab-containers').hidden;") is False
            assert script("return document.querySelector('#containers-empty').classList.contains('hidden');")
            assert script("return document.querySelector('#containers-not-saved').classList.contains('hidden');")

            # A new container is offered every color and icon, and starts with a color that no container has.
            script("document.querySelector('#container-add').click();")
            state = dialog_state()
            assert state["open"] and state["title"] == "Add container", state
            assert state["colors"] == ["blue", "turquoise", "green", "yellow", "orange", "red", "pink", "purple"], state
            assert state["icons"] == ["circle", "person", "briefcase", "money", "cart", "gift", "heart", "star"], state
            assert state["color"] == "blue" and state["icon"] == "circle", state
            assert not state["canRemove"], state

            # A container needs a name, and one that no other container has.
            fill_dialog("   ", None, None)
            assert script("return document.querySelector('#container-name').classList.contains('error');")
            assert dialog_state()["open"]

            fill_dialog("work", "green", "money")
            assert wait_for_error() == "Another container has this name already."
            assert dialog_state()["open"]
            # NB: Nothing was saved yet, so the file is still the one from before containers had icons.
            assert saved_containers(json.loads(containers_file.read_text())) == [("Work", "orange", None)]

            fill_dialog("  Banking  ", "green", "money")
            wait_for_rows([["Work", "orange", "circle"], ["Banking", "green", "money"]])
            saved = wait_for_saved(
                containers_file,
                lambda saved: saved_containers(saved) == [("Work", "orange", "circle"), ("Banking", "green", "money")],
            )
            banking_id = saved["containers"][1]["id"]
            assert banking_id != 1, saved

            # A container can be renamed and given another color and icon, but not the name of another container.
            edit("Work")
            state = dialog_state()
            assert state["open"] and state["title"] == "Edit container", state
            assert (state["name"], state["color"], state["icon"]) == ("Work", "orange", "circle"), state
            assert state["canRemove"] and not state["confirmsRemoval"], state

            fill_dialog("banking", "purple", "briefcase")
            assert wait_for_error() == "Another container has this name already."
            assert saved_containers(json.loads(containers_file.read_text()))[0] == ("Work", "orange", "circle")

            fill_dialog("Office", "purple", "briefcase")
            wait_for_rows([["Office", "purple", "briefcase"], ["Banking", "green", "money"]])
            saved = wait_for_saved(
                containers_file,
                lambda saved: (
                    saved_containers(saved) == [("Office", "purple", "briefcase"), ("Banking", "green", "money")]
                ),
            )
            assert [container["id"] for container in saved["containers"]] == [1, banking_id], saved

            # A site can be told to always open in a container. It is saved as the host name of what was typed.
            assert script("return document.querySelector('#container-sites').classList.contains('hidden');") is False
            assert script(
                "return Array.from(document.querySelectorAll('#container-site-container option'))"
                ".map(option => option.textContent);"
            ) == ["Office", "Banking"]
            wait_for_sites([])
            assert not script("return document.querySelector('#container-sites-empty').classList.contains('hidden');")

            assign_site("https://Bank.Example/login?next=1", "Banking")
            wait_for_sites([["bank.example", "Banking"]])
            assert script("return document.querySelector('#container-site').value;") == ""
            assert script("return document.querySelector('#container-sites-empty').classList.contains('hidden');")
            assign_site("intranet.example", "Office")
            wait_for_sites([["bank.example", "Banking"], ["intranet.example", "Office"]])
            assign_site("mail.intranet.example", "Banking")
            wait_for_sites(
                [["bank.example", "Banking"], ["intranet.example", "Office"], ["mail.intranet.example", "Banking"]]
            )

            # What names no site is refused, and so is a name that would cover every site that ends in it.
            for not_a_site in ["not a site", "com"]:
                assign_site(not_a_site, "Office")
                wait_for_sites(
                    [["bank.example", "Banking"], ["intranet.example", "Office"], ["mail.intranet.example", "Banking"]],
                    "This is not the address of a site.",
                )
                assert script("return document.querySelector('#container-site').value;") == not_a_site

            # A site is in one container: assigning it again moves it.
            assign_site("bank.example", "Office")
            wait_for_sites(
                [["bank.example", "Office"], ["intranet.example", "Office"], ["mail.intranet.example", "Banking"]]
            )
            saved = wait_for_saved(
                containers_file,
                lambda saved: (
                    saved["siteAssignments"]
                    == [
                        {"site": "bank.example", "container": 1},
                        {"site": "intranet.example", "container": 1},
                        {"site": "mail.intranet.example", "container": banking_id},
                    ]
                ),
            )

            unassign_site("intranet.example")
            wait_for_sites([["bank.example", "Office"], ["mail.intranet.example", "Banking"]])
            wait_for_saved(
                containers_file,
                lambda saved: (
                    [assignment["site"] for assignment in saved["siteAssignments"]]
                    == ["bank.example", "mail.intranet.example"]
                ),
            )

        # What the settings page saved is what the next launch lists.
        with run_browser(webdriver_binary, directory) as (command, script):
            (
                wait_for_rows,
                open_settings,
                fill_dialog,
                wait_for_error,
                dialog_state,
                edit,
                wait_for_sites,
                assign_site,
                unassign_site,
            ) = page_helpers(command, script)
            open_settings([["Office", "purple", "briefcase"], ["Banking", "green", "money"]])
            wait_for_sites([["bank.example", "Office"], ["mail.intranet.example", "Banking"]])

            # Removing a container takes a second click, on a button that says what is lost.
            edit("Office")
            script("document.querySelector('#container-remove').click();")
            state = dialog_state()
            assert state["open"] and state["confirmsRemoval"], state
            assert saved_containers(json.loads(containers_file.read_text())) == [
                ("Office", "purple", "briefcase"),
                ("Banking", "green", "money"),
            ]

            script("document.querySelector('#container-remove-confirm').click();")
            wait_for_rows([["Banking", "green", "money"]])
            saved = wait_for_saved(
                containers_file, lambda saved: saved_containers(saved) == [("Banking", "green", "money")]
            )

            # The sites of a removed container are assigned to nothing anymore.
            wait_for_sites([["mail.intranet.example", "Banking"]])
            assert saved["siteAssignments"] == [{"site": "mail.intranet.example", "container": banking_id}], saved

            # The name of a removed container is free again, and its ID is not.
            script("document.querySelector('#container-add').click();")
            assert dialog_state()["color"] == "blue"
            fill_dialog("Office", "red", "star")
            wait_for_rows([["Banking", "green", "money"], ["Office", "red", "star"]])
            saved = wait_for_saved(
                containers_file,
                lambda saved: saved_containers(saved) == [("Banking", "green", "money"), ("Office", "red", "star")],
            )
            assert saved["containers"][1]["id"] not in (1, banking_id), saved

    print("PASS: Containers are added, changed and removed and sites are assigned in the settings page")


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("webdriver_binary")
    args = parser.parse_args()
    run_test(args.webdriver_binary)
