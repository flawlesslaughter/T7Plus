#pragma once
// The updater's OWN version: a plain number, separate from T7Plus versions. Raise it by 1 for every published change to the updater.
// The manifests offer a newer one in "updater": {"version": "3", "notes", "url", "sha256"} (url = a zip with only T7PlusUpdater.exe).
// 1 = every updater before this existed (no number in the file).
#ifndef T7PLUS_UPDATER_BUILD
#define T7PLUS_UPDATER_BUILD "3"
#endif
