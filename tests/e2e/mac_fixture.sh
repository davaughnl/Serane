#!/bin/bash
# Build a dedicated disposable window. No input goes to an existing user application.
set -eu
cd "$(dirname "$0")/../.."
fixture="$(mktemp -d)/AutomationFixture.app"
mkdir -p "$fixture/Contents/MacOS"
cat >"$fixture/Contents/Info.plist" <<'PLIST'
<plist version="1.0"><dict>
<key>CFBundleIdentifier</key><string>local.pikachu.AutomationFixture</string>
<key>CFBundleExecutable</key><string>Fixture</string>
<key>CFBundlePackageType</key><string>APPL</string>
</dict></plist>
PLIST
swiftc -module-cache-path build/swift-modules tests/AutomationFixture.swift -o "$fixture/Contents/MacOS/Fixture"
"$fixture/Contents/MacOS/Fixture" &
child=$!
trap 'kill "$child" 2>/dev/null || true' EXIT
sleep 1
python3 tests/e2e/automation_test.py build/pikachu --computer --fixture
