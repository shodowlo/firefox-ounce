#!/bin/bash
# Makes profile-ff-nojit.ext4: a Firefox profile preloaded with prefs that let it run
# under gx (no sandbox, no telemetry/welcome, JIT on). Mounted at /root; launch
# firefox with --profile /root/ffprofile. Run in cnx-gx.
set -u
OUT=/work/firefox-out
P=$OUT/ffprofile-root-nojit
rm -rf "$P"; mkdir -p "$P/ffprofile"
cat >"$P/ffprofile/user.js" <<'EOF'
// gx: no content sandbox (LKL has no user namespaces / seccomp install)
user_pref("security.sandbox.content.level", 0);
user_pref("media.cubeb.sandbox", false);
// keep JIT on (the whole point): baseline + Ion + wasm
user_pref("javascript.options.baselinejit", false);
user_pref("javascript.options.ion", false);
user_pref("javascript.options.blinterp", false);
user_pref("javascript.options.native_regexp", false);
user_pref("javascript.options.wasm", false);
user_pref("javascript.options.wasm_baselinejit", true);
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
user_pref("browser.tabs.remote.separatePrivilegedContentProcess", false);
user_pref("browser.tabs.remote.separatePrivilegedMozillaWebContentProcess", false);
user_pref("browser.tabs.remote.separateFileUriProcess", false);
user_pref("browser.preferences.experimental.hidden", true);
user_pref("toolkit.telemetry.unified", false);
user_pref("browser.newtabpage.enabled", false);
user_pref("browser.startup.page", 0);
// rendering: let it use EGL/GL (gx provides OunceVK); allow software fallback
user_pref("gfx.x11-egl.force-enabled", false);
user_pref("widget.dmabuf.force-enabled", false);
user_pref("layers.gpu-process.enabled", false);
EOF
echo "times.json" ; echo '{"created":0}' >"$P/ffprofile/times.json"
size=256
rm -f "$OUT/profile-ff-nojit.ext4"
mke2fs -q -t ext4 -L profile -d "$P" "$OUT/profile-ff-nojit.ext4" "${size}M" || exit 1
echo "$OUT/profile-ff-nojit.ext4 ready ($size MB)"; ls -la "$OUT/profile-ff-nojit.ext4"
