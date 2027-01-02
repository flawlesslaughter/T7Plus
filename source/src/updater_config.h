#pragma once

// GitHub manifest URL for Tekken 7+ Core updates.
// Hosted on the hidden "meta" branch so GitHub Release Assets stay clean (zip only, no manifest.json clutter).
// Can also be overridden via t7plus.ini -> [Updater] ManifestUrl=... or CLI --manifest <url>.
#define T7PLUS_DEFAULT_MANIFEST_URL L"https://raw.githubusercontent.com/flawlesslaughter/T7Plus/meta/manifest.json"

// Pre-releases (the updater's Pre-release tab) live in their own repository, so they never mix with official releases.
// Override: t7plus.ini -> [Updater] PreReleaseManifestUrl=...
#define T7PLUS_PRERELEASE_MANIFEST_URL L"https://raw.githubusercontent.com/flawlesslaughter/T7Plus-PlayTest/meta/manifest.json"
