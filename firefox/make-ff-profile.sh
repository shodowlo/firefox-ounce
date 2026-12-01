#!/bin/bash
# Makes profile-ff.ext4: a Firefox profile preloaded with prefs that let it run
# under gx (no sandbox, no telemetry/welcome, JIT on). Mounted at /root; launch
# firefox with --profile /root/ffprofile. Run in cnx-gx.
set -u
OUT=/work/firefox-out
P=$OUT/ffprofile-root
rm -rf "$P"; mkdir -p "$P/ffprofile"
cat >"$P/ffprofile/user.js" <<'EOF'
// gx: no content sandbox (LKL has no user namespaces / seccomp install)
user_pref("security.sandbox.content.level", 0);
user_pref("media.cubeb.sandbox", false);
// No Gecko media plugins (their process died as it began); FFmpeg decodes H.264.
user_pref("media.gmp-provider.enabled", false);
user_pref("media.gmp-gmpopenh264.enabled", false);
user_pref("media.gmp-gmpopenh264.autoupdate", false);
user_pref("media.gmp-widevinecdm.enabled", false);
user_pref("media.gmp-widevinecdm.autoupdate", false);
user_pref("media.gmp.decoder.enabled", false);
user_pref("media.eme.enabled", false);
// Made for fingers: the toolbar's touch density, a finger held down selects.
user_pref("browser.uidensity", 2);
user_pref("ui.click_hold_context_menus", true);
// In English; no translation offered on its own.
user_pref("intl.locale.requested", "en-US");
user_pref("extensions.autoDisableScopes", 0);
user_pref("extensions.startupScanScopes", 4);
user_pref("browser.translations.automaticallyPopup", false);
// keep JIT on (the whole point): baseline + Ion + wasm
user_pref("javascript.options.baselinejit", true);
user_pref("javascript.options.ion", true);
user_pref("javascript.options.wasm", true);
user_pref("javascript.options.wasm_baselinejit", true);
// W^X in the pages' processes too (Firefox's default is RWX there, for speed):
// the Switch 2 has no RWX, and gx turns code RW <-> RX at each mprotect.
user_pref("javascript.options.content_process_write_protect_code", true);
// gx's wl_touch is the console's touch screen: Firefox's detection (2) did not
// see it under Wayland and dropped every touch (GTK makes no clicks of them).
user_pref("dom.w3c_touch_events.enabled", 1);
user_pref("apz.allow_zooming", true);
// quiet first run
user_pref("browser.shell.checkDefaultBrowser", false);
user_pref("datareporting.policy.dataSubmissionEnabled", false);
user_pref("datareporting.healthreport.uploadEnabled", false);
user_pref("toolkit.telemetry.enabled", false);
user_pref("browser.aboutwelcome.enabled", false);
user_pref("browser.startup.homepage_override.mstone", "ignore");
user_pref("startup.homepage_welcome_url", "");
user_pref("browser.startup.firstrunSkipsHomepage", true);
user_pref("extensions.autoDisableScopes", 0);
user_pref("toolkit.startup.max_resumed_crashes", -1);
user_pref("browser.sessionstore.resume_from_crash", false);
// a single content process to start simple
user_pref("dom.ipc.processCount", 1);
user_pref("fission.autostart", false);
// gx: its vfork cannot run a fork server (fork without exec): plain fork+exec
user_pref("dom.ipc.forkserver.enable", false);
// gx on the Switch 2: no shared memory, so every process has its own copy of
// libxul (~270 MB). Seven of them filled the console: as few as can be, the
// browser and one process for every page.
user_pref("dom.ipc.processCount.webIsolated", 1);
user_pref("dom.ipc.processPrelaunch.enabled", false);
user_pref("dom.ipc.keepProcessesAlive.web", 0);
user_pref("network.process.enabled", false);
user_pref("media.rdd-process.enabled", false);
user_pref("media.utility-process.enabled", false);
user_pref("extensions.webextensions.remote", false);
// No limit on how long a script runs: on the console, uBlock Origin's first
// compilation of its lists took longer than the 10 s allowed, was stopped,
// and started over at each start (its icon yellow, its popup empty).
user_pref("dom.max_script_run_time", 0);
user_pref("dom.max_chrome_script_run_time", 0);
user_pref("dom.max_ext_content_script_run_time", 0);
// No WebAssembly: on the Switch 2 a page running it (twitch's player, games
// ported to the web) ended the whole program after a while, the JavaScript
// JIT on or not in its compilers; without it, a tour of fifteen sites went to
// its end with the JIT on in the pages' processes.
user_pref("javascript.options.wasm", false);
user_pref("browser.tabs.remote.separatePrivilegedContentProcess", false);
user_pref("browser.tabs.remote.separatePrivilegedMozillaWebContentProcess", false);
user_pref("browser.tabs.remote.separateFileUriProcess", false);
user_pref("browser.preferences.experimental.hidden", true);
user_pref("toolkit.telemetry.unified", false);
// The new tab's page: shortcuts to touch, without sponsors or stories.
user_pref("browser.newtabpage.enabled", true);
user_pref("browser.newtabpage.activity-stream.showSponsored", false);
user_pref("browser.newtabpage.activity-stream.showSponsoredTopSites", false);
user_pref("browser.newtabpage.activity-stream.feeds.section.topstories", false);
user_pref("browser.newtabpage.activity-stream.feeds.snippets", false);
user_pref("browser.newtabpage.activity-stream.showWeather", false);
user_pref("browser.toolbars.bookmarks.visibility", "never");
user_pref("browser.startup.page", 1);
user_pref("browser.startup.homepage", "about:home");
// rendering: the console's GPU through gx's EGL (zink over NVK, OpenGL ES 3.2):
// WebRender on it, whatever Firefox's list of drivers says of zink; no dmabuf
// (gx has none), no GPU process (one more ~270 MB libxul).
user_pref("gfx.webrender.all", true);
user_pref("layers.acceleration.force-enabled", true);
user_pref("gfx.webrender.compositor", false);
user_pref("widget.dmabuf.force-enabled", false);
user_pref("media.hardware-video-decoding.enabled", false);
user_pref("layers.gpu-process.enabled", false);
EOF
echo "times.json" ; echo '{"created":0}' >"$P/ffprofile/times.json"
size=256
rm -f "$OUT/profile-ff.ext4"
mke2fs -q -t ext4 -L profile -d "$P" "$OUT/profile-ff.ext4" "${size}M" || exit 1
echo "$OUT/profile-ff.ext4 ready ($size MB)"; ls -la "$OUT/profile-ff.ext4"
