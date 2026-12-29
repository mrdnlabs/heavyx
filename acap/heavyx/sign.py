#!/usr/bin/env python3
"""Sign an ACAP package with Axis's free ACAP Signing Service.

    python sign.py HeavyX_1_7_0_aarch64.eap

Axis has no documented API for this, so the script drives the web page
https://www.axis.com/support/acap-signing in a Chrome window of its own:

1. You sign in to My Axis in that window. The script never sees or stores your
   password.
2. You read and accept the signing terms, which Axis shows every time. With
   --accept-terms the script ticks the box for you: use it only if you have read
   them and agree.
3. The script checks that the account shown is the one the package was built
   for, uploads the package, and saves signed_<name>.eap next to it.
4. It checks that the signed file is your package plus a signature.

The window has its own profile (~/.axis-acap-signing), apart from your normal
browser. That matters: Axis's signing server keeps its own login, so a browser
that once used another account can go on signing as that account.

Needs: pip install playwright, and Google Chrome.
"""
import argparse
import json
import re
import sys
import tarfile
import time
from pathlib import Path

PAGE = "https://www.axis.com/support/acap-signing"
PROFILE = Path.home() / ".axis-acap-signing"
SIGNATURE = b"-----BEGIN PGP SIGNATURE-----"


def fail(message):
    sys.exit(f"NOT SIGNED: {message}")


def say(message):
    print(time.strftime("%H:%M:%S"), message, flush=True)


def identity(eap):
    """The vendor and vendor ID the package was built with."""
    try:
        with tarfile.open(eap) as tar:
            manifest = json.load(tar.extractfile("manifest.json"))
    except (tarfile.TarError, KeyError, OSError, ValueError) as error:
        fail(f"cannot read manifest.json in {eap}: {error}")
    setup = manifest["acapPackageConf"]["setup"]
    if not manifest.get("schemaVersion", "").startswith("2."):
        fail("Axis only signs packages with manifest schema 2.x")
    return setup.get("vendor", ""), setup.get("vendorId", "")


def problem_with(original, signed):
    """Why the signed file is not the original plus a signature, or None."""
    before, after = Path(original).read_bytes(), Path(signed).read_bytes()
    if not after.startswith(before):
        return "its contents are not the package that was sent"
    # Axis appends an armoured PGP signature and a 16-byte trailer.
    tail = after[len(before):]
    if not (tail.startswith(SIGNATURE) and b"-----END PGP SIGNATURE-----" in tail):
        return "it has no signature"
    return None


def account_shown(app):
    """The vendor and vendor ID in the page's example, once it has loaded."""
    text = app.evaluate("e => e.shadowRoot ? e.shadowRoot.textContent : ''")
    vendor = re.search(r'"vendor":\s*"([^"]+)"', text)
    vendor_id = re.search(r'"vendorId":\s*"([^"]+)"', text)
    return (vendor.group(1), vendor_id.group(1)) if vendor and vendor_id else None


def wait_for_account(page, accept_terms, minutes):
    """Wait while the user signs in and accepts the terms."""
    from playwright.sync_api import Error

    deadline = time.monotonic() + minutes * 60
    told = None
    while time.monotonic() < deadline:
        state = "sign in to My Axis in the Chrome window"
        try:
            app = page.locator("axis-app-acap")
            if page.url.startswith(PAGE) and app.count():
                terms = app.get_by_role("button", name="Agree", exact=True)
                if terms.count() and terms.is_visible():
                    state = "read and accept the signing terms in the Chrome window"
                    if accept_terms:
                        app.get_by_role("checkbox").check()
                        terms.click()
                        state = "terms accepted, waiting for the page"
                elif (shown := account_shown(app)):
                    return shown
                else:
                    login = app.get_by_role("link", name="Proceed to login")
                    if login.count():
                        login.click()
        except Error as error:
            if page.is_closed():
                fail("the Chrome window was closed")
            if "navigat" not in str(error) and "destroyed" not in str(error):
                say(f"(page not ready: {str(error).splitlines()[0]})")
        if state != told:
            say(f"Waiting: {state}")
            told = state
        page.wait_for_timeout(1000)
    fail(f"nobody signed in and accepted the terms within {minutes} minutes")


def main():
    parser = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    parser.add_argument("eap", type=Path)
    parser.add_argument("--accept-terms", action="store_true",
                        help="accept Axis's signing terms for you (read them first)")
    parser.add_argument("--wait", type=int, default=10, metavar="MINUTES",
                        help="how long to wait for you to sign in (default 10)")
    args = parser.parse_args()

    eap = args.eap.resolve()
    if not eap.is_file():
        fail(f"no such file: {eap}")
    wanted = identity(eap)
    if SIGNATURE in eap.read_bytes()[-4096:]:
        fail("this package is already signed")
    signed = eap.with_name(f"signed_{eap.name}")
    say(f"Package {eap.name}, vendor {wanted[0]}, ID {wanted[1]}")

    try:
        from playwright.sync_api import TimeoutError as Timeout, sync_playwright
    except ImportError:
        fail("Playwright is missing: pip install playwright")

    with sync_playwright() as playwright:
        browser = playwright.chromium.launch_persistent_context(
            PROFILE, channel="chrome", headless=False, no_viewport=True,
            accept_downloads=True)
        try:
            page = browser.pages[0] if browser.pages else browser.new_page()
            page.goto(PAGE, wait_until="domcontentloaded")
            shown = wait_for_account(page, args.accept_terms, args.wait)
            if shown != wanted:
                fail(f"the page is signed in as {shown[0]} (ID {shown[1]}), but the "
                     f"package is for {wanted[0]} (ID {wanted[1]}). Close the window, "
                     f"delete {PROFILE} and try again.")
            say(f"Signed in as {shown[0]}. Uploading...")

            app = page.locator("axis-app-acap")
            app.locator('input[type="file"]').set_input_files(eap)
            try:
                with page.expect_download(timeout=5 * 60 * 1000) as download:
                    app.get_by_role("button", name=re.compile("sign acap", re.I)).click()
                temporary = eap.with_name(f"part_{eap.name}")
                download.value.save_as(temporary)
            except Timeout:
                text = app.evaluate("e => e.shadowRoot.textContent")
                fail(f"no signed file came back. End of the page: ...{text[-400:]}")
        finally:
            browser.close()

    problem = problem_with(eap, temporary)
    if problem:
        temporary.unlink()
        fail(f"Axis returned a file, but {problem}")
    temporary.replace(signed)
    say(f"SIGNED: {signed}")


if __name__ == "__main__":
    main()
