# Build & release guide

How to build `Saif.app` and ship a signed, notarized release. Apple Silicon (arm64) only; the bundle is self-contained (only system frameworks, SDL3/Unicorn/Capstone are statically linked, no game assets).

## Versioning

The root `VERSION` file (one line, e.g. `0.0.1`) is the single source of truth.
- CMake reads it as `SAIF_VERSION` (shown in the launcher heading).
- `tools/package_app.sh` stamps it into `CFBundleShortVersionString` and `CFBundleVersion` in the bundle's Info.plist, and names the release zip `build/Saif.zip` (fixed name so the website can link `https://github.com/saif-runtime/saif-runtime/releases/latest/download/Saif.zip`).
- Bump it by editing `VERSION` only. Do not edit the version in `packaging/Info.plist`.

## Auto-update (Sparkle)

Developer ID builds (`--sign` / `--notarize`) embed Sparkle 2 (`Contents/Frameworks/Sparkle.framework`, downloaded and checksum-pinned by `package_app.sh` into `build/sparkle`). The launcher loads it at runtime (`startSparkle` in `src/launcher.mm`); Sparkle then checks the feed daily, and the user installs with one click (download, verify, replace the app, relaunch). Ad-hoc dev builds have no Sparkle (the "Check for Updates…" menu item is disabled there); `SAIF_NO_UPDATE_CHECK=1` also turns it off.
- Publish as a normal release (not draft/pre-release): the feed URL follows GitHub's Latest release.

- Feed: `https://github.com/saif-runtime/saif-runtime/releases/latest/download/appcast.xml` (`SUFeedURL` in `packaging/Info.plist`).
- `--notarize` also writes `build/appcast.xml`, signed with the EdDSA key. **Upload both `Saif.zip` and `appcast.xml` to the release** (the only change to the release steps).
- One-time: `build/sparkle/bin/generate_keys` (run `tools/package_app.sh --sign` once first to fetch Sparkle). The private key goes in the login keychain. Losing it means existing installs can never update. The public key is stamped into Info.plist as `SUPublicEDKey` at build time.
- **Key backup:** keep an offline copy of the private key (`generate_keys -x` exports it, `generate_keys -f <file>` restores it; run `tools/package_app.sh --sign` first if `build/sparkle` is missing) and check with `generate_keys -p` that the public key matches `SUPublicEDKey` in an existing release's Info.plist. Never commit the key.
- Installs older than the first Sparkle release have no updater and still need one manual download.

## Build commands

```bash
cmake -S . -B build -G Ninja              # first time only
tools/package_app.sh                      # dev build: ad-hoc signed, hardened runtime
tools/package_app.sh --sign               # signed with Developer ID, NOT notarized
tools/package_app.sh --notarize           # signed + notarized + stapled -> build/Saif.zip
```

All variants build `build/Saif.app` (the script runs `ninja saif-core` itself). An optional icon path (>=1024px square PNG) can be passed; default is `packaging/icon.png`.

Why the hardened runtime: notarization requires it, and the JIT allocates code with `MAP_JIT`, so `packaging/entitlements.plist` grants `com.apple.security.cs.allow-jit`. Without it a notarized build crashes at launch. Every build (including ad-hoc) is signed with the runtime flag and this entitlement, so JIT problems show up in dev builds too.

## One-time setup (already done on the maintainer's Mac)

1. **Developer ID Application certificate** (paid Apple Developer account, Account Holder only): Xcode > Settings > Accounts > Manage Certificates > + > Developer ID Application. Verify with `security find-identity -v -p codesigning`; there should be a `Developer ID Application: <Name> (<TEAMID>)` line. `--sign` finds this identity automatically (override with `SIGN_IDENTITY="..."`).
2. **Notary profile** (stored in the keychain, never in the repo):
   1. Create an app-specific password at account.apple.com > Sign-In and Security > App-Specific Passwords.
   2. `xcrun notarytool store-credentials saif-notary --apple-id <apple-id> --team-id <TEAMID>` (it prompts for the password).
   `--notarize` uses profile `saif-notary` by default (override with `NOTARY_PROFILE=...`).
3. **First signing run** must be done in an interactive terminal: macOS shows a keychain dialog ("codesign wants to use key"); enter the login password and choose **Always Allow**. Without that, signing from a non-interactive shell fails with `errSecInternalComponent`. If it still fails, install the "Developer ID - G2" intermediate certificate from apple.com/certificateauthority.

## Release checklist

1. **Make sure main is releasable.** Working tree clean, game reaches the menu (`./build/saif-core ~/gtasa`, or drive it with the dev MCP).
2. **Bump `VERSION`** (e.g. `0.0.1` -> `0.0.2`). Update `docs/STATUS.md` (done / next / known issues).
3. **Commit** the bump (`Release 0.0.2`), then optionally tag it: `git tag 0.0.2`. Push commit and tag when ready.
4. **Build, sign, notarize:**
   ```bash
   tools/package_app.sh --notarize
   ```
   Submits to Apple and waits (usually 1-5 min). On success it staples the ticket, runs `spctl -a -vv`, and writes `build/Saif.zip`.
5. **Verify the artifact:**
   ```bash
   codesign --verify --strict --verbose=2 build/Saif.app
   spctl -a -vv build/Saif.app        # expect: accepted, source=Notarized Developer ID
   xcrun stapler validate build/Saif.app
   ```
6. **Test as a user would.** Also confirm "Check for Updates…" is enabled and opens Sparkle's dialog (if the framework fails to load there is no fallback, so updates would silently stop). Copy the zip to another Mac or a fresh user account (or download it via a browser so it gets the quarantine flag), unzip, double-click. It must open with no Gatekeeper warning and reach the launcher, and the game must reach the menu with a real install.
7. **Publish** `build/Saif.zip` (e.g. a GitHub release for tag `<version>`, no `v` prefix: the appcast URLs assume it). Do not distribute an un-notarized `--sign` build; other Macs will warn.

## Troubleshooting

- **Notarization rejected / Invalid:** `xcrun notarytool history --keychain-profile saif-notary`, then `xcrun notarytool log <submission-id> --keychain-profile saif-notary`. Common causes: missing hardened runtime or timestamp (the script sets both for `--sign`), unsigned nested binaries (the bundle currently has none).
- **`errSecInternalComponent` when signing:** see one-time setup step 3.
- **`No Keychain password item found for profile`:** redo `store-credentials` (step 2).
- **App crashes immediately after signing:** check the entitlement is present: `codesign -d --entitlements - build/Saif.app | grep allow-jit`.
- **Users on Intel Macs / macOS < 13:** unsupported (arm64 only, `LSMinimumSystemVersion` is 13.0 in `packaging/Info.plist`).
- **Quarantine workaround for unsigned dev builds:** `xattr -dr com.apple.quarantine Saif.app`.

## Rules

- Never commit certificates, `.p12` files, app-specific passwords or API keys.
- The bundle must never contain game assets (see CLAUDE.md prime directives).
