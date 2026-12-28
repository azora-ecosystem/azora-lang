#!/usr/bin/env python3
"""AZORA_LLVM_RUNNER for a dedicated iOS development app. See README.md."""
import os
from pathlib import Path
import plistlib
import re
import select
import shutil
import signal
import subprocess
import sys
import uuid


def required(name):
    value = os.environ.get(name)
    if not value:
        raise SystemExit(f"[watch] set {name} for the iOS development app")
    return value


def sign(app, identifier):
    profile = Path(required("AZORA_IOS_PROFILE"))
    identity = required("AZORA_CODESIGN_IDENTITY")
    data = plistlib.loads(subprocess.check_output(["security", "cms", "-D", "-i", profile]))
    allowed = data["Entitlements"]
    prefix = data["ApplicationIdentifierPrefix"][0]
    app_id = prefix + "." + identifier
    pattern = allowed["application-identifier"]
    matches = app_id.startswith(pattern[:-1]) if pattern.endswith("*") else app_id == pattern
    if not matches or not allowed.get("get-task-allow") or not data.get("ProvisionedDevices"):
        raise SystemExit("[watch] use an iOS development profile covering " + identifier)
    entitlements = app.parent / "entitlements.plist"
    entitlements.write_bytes(plistlib.dumps({
        "application-identifier": app_id,
        "com.apple.developer.team-identifier": allowed["com.apple.developer.team-identifier"],
        "get-task-allow": True,
    }))
    shutil.copyfile(profile, app / "embedded.mobileprovision")
    subprocess.run(["codesign", "--force", "--sign", identity, "--entitlements", entitlements,
                    "--generate-entitlement-der", app], check=True)
    subprocess.run(["codesign", "--verify", "--strict", app], check=True)


def launch(image, work, args):
    identifier = required("AZORA_IOS_BUNDLE_ID")
    if not re.fullmatch(r"[A-Za-z0-9-]+(?:\.[A-Za-z0-9-]+)+", identifier):
        raise SystemExit("[watch] invalid iOS bundle identifier")
    build = subprocess.check_output(["xcrun", "vtool", "-show-build", image], text=True)
    platform = re.search(r"platform\s+(\w+)", build)
    if not platform or platform[1] not in ("IOS", "IOSSIMULATOR"):
        raise SystemExit("[watch] expected an iOS image")
    simulator = platform[1] == "IOSSIMULATOR"
    app = work / "AzoraWatch.app"
    app.mkdir(exist_ok=True)
    shutil.copy2(image, app / "AzoraWatch")
    info = dict(CFBundleExecutable="AzoraWatch", CFBundleIdentifier=identifier,
                CFBundleName="AzoraWatch", CFBundlePackageType="APPL",
                CFBundleVersion=str(int(image.stem)), CFBundleShortVersionString="1.0",
                CFBundleSupportedPlatforms=["iPhoneSimulator" if simulator else "iPhoneOS"],
                UIDeviceFamily=[1, 2], UILaunchScreen={}, LSRequiresIPhoneOS=True)
    (app / "Info.plist").write_bytes(plistlib.dumps(info))
    session = str(uuid.uuid4())
    if simulator:
        device = required("AZORA_SIMULATOR")
        sim = ["xcrun", "simctl"]
        subprocess.run(sim + ["install", device, app], check=True)
        container = subprocess.check_output(sim + ["get_app_container", device, identifier, "data"], text=True)
        command = sim + ["launch", "--console", "--terminate-running-process", device, identifier, session]

        def stage(source, name):
            shutil.copyfile(source, Path(container.strip()) / "tmp" / name)
    else:
        device = required("AZORA_IOS_DEVICE")
        sign(app, identifier)
        ctl = ["xcrun", "devicectl", "device"]
        subprocess.run(ctl + ["install", "app", "--device", device, app], check=True)
        command = ctl + ["process", "launch", "--console", "--terminate-existing",
                         "--device", device, identifier, "--", session]

        def stage(source, name):
            subprocess.run(ctl + ["copy", "to", "--device", device, "--domain-type", "appDataContainer",
                                  "--domain-identifier", identifier, "--source", source,
                                  "--destination", "tmp/" + name], check=True)

    # The compiler can coalesce writes. Read all complete commands, and
    # monitor the console process even when no further edits arrive.
    child = subprocess.Popen(command + args, stdin=subprocess.DEVNULL)
    marker = work / "update.ready"
    sequence = 0

    def publish(generation):
        nonlocal sequence
        if generation:
            stage(work / f"{generation}.patch", f"{session}-{generation}.patch")
        marker.write_text(f"{generation}\n")
        stage(marker, f"{session}-{sequence + 1}.ready")
        sequence += 1

    def terminate(*_):
        if child.poll() is None:
            child.terminate()

    signal.signal(signal.SIGTERM, terminate)
    pending = b""
    try:
        while child.poll() is None:
            if not select.select([0], [], [], 0.1)[0]:
                continue
            chunk = os.read(0, 4096)
            if not chunk:
                publish(0)
                return child.wait()
            pending += chunk
            while b"\n" in pending:
                line, pending = pending.split(b"\n", 1)
                generation, _ = map(int, line.split())
                publish(generation)
        return child.returncode
    finally:
        terminate()
        child.wait()


if __name__ == "__main__":
    sys.exit(launch(Path(sys.argv[1]), Path(sys.argv[2]), sys.argv[3:]))
