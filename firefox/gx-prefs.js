// gx: Firefox preferences read at each start from the SD card
// (sdmc:/switch/chromium-nx/Downloads/gx-prefs.js, see autoconfig/mozilla.cfg).
// 1080p: draw at the screen's scale (gx tells 1.5 with wp_fractional_scale_v1).
user_pref("widget.wayland.fractional-scale.enabled", true);
// gx's EGL window surfaces do not keep the last picture: no partial present
// (WebRender redrew only what changed, and tiles of the page stayed blank).
user_pref("gfx.webrender.max-partial-present-rects", 0);
// No Gecko media plugins (OpenH264, Widevine): their process died as it
// began, taking everything with it; FFmpeg decodes H.264.
user_pref("media.gmp-provider.enabled", false);
user_pref("media.gmp-gmpopenh264.enabled", false);
user_pref("media.gmp-gmpopenh264.autoupdate", false);
user_pref("media.gmp-widevinecdm.enabled", false);
user_pref("media.gmp-widevinecdm.autoupdate", false);
user_pref("media.gmp.decoder.enabled", false);
user_pref("media.eme.enabled", false);
// Video decoded in the RDD process, as Firefox means it: without it, YouTube
// says the browser cannot play its videos (written out: a preference from
// here stays in the profile once set).
user_pref("media.rdd-process.enabled", true);
// Its sound decoded in the RDD process too, not in a utility process: a stock
// kaiHEN's room for code holds Firefox, a page's process and the RDD, no
// fourth. Asked for by every page with a video (Reddit, YouTube...), the
// utility process found no room, and the whole program ended there.
user_pref("media.utility-process.enabled", false);
user_pref("media.allow-audio-non-utility", true);
// And one process for all the pages (a stock kaiHEN: a second one found no
// room for libxul, and its tab crashed), none for a validator of scripts.
user_pref("fission.autostart", false);
user_pref("dom.ipc.processCount", 1);
user_pref("dom.ipc.processCount.webIsolated", 1);
user_pref("dom.ipc.processPrelaunch.enabled", false);
user_pref("browser.tabs.remote.separatePrivilegedContentProcess", false);
user_pref("browser.tabs.remote.separatePrivilegedMozillaWebContentProcess", false);
user_pref("browser.tabs.remote.separateFileUriProcess", false);
user_pref("browser.opaqueResponseBlocking.javascriptValidator", false);
// No "New Tab" page: Firefox gives it a process of its own whatever is said
// above (privilegedabout), and a stock kaiHEN has no room for that one next to
// the sites' process: every tab then crashed. New tabs and the start are blank.
user_pref("browser.newtabpage.enabled", false);
user_pref("browser.startup.homepage", "about:blank");
// Made for fingers: the toolbar's touch density (larger buttons), and a
// finger held down opens the context menu (a link in a new tab, copy...).
user_pref("browser.uidensity", 2);
user_pref("ui.click_hold_context_menus", true);
// In English (written out: a value set from here stays in the profile); no
// translation offered on its own.
user_pref("intl.locale.requested", "en-US");
user_pref("extensions.autoDisableScopes", 0);
user_pref("browser.translations.automaticallyPopup", false);
user_pref("extensions.startupScanScopes", 4);
// The new tab's page: shortcuts to touch, without sponsors or stories.
user_pref("browser.newtabpage.activity-stream.showSponsored", false);
user_pref("browser.newtabpage.activity-stream.showSponsoredTopSites", false);
user_pref("browser.newtabpage.activity-stream.feeds.section.topstories", false);
user_pref("browser.newtabpage.activity-stream.feeds.snippets", false);
user_pref("browser.newtabpage.activity-stream.showWeather", false);
// No bookmarks bar on new tabs: the screen's height is the page's.
user_pref("browser.toolbars.bookmarks.visibility", "never");
// Started without an address (the launcher's tile): its home, the shortcuts.
user_pref("browser.startup.page", 1);
// Extensions in the main process, not one of their own: a process less of
// the 2.6 GB there is (uBlock Origin installed, the next start ran out).
user_pref("extensions.webextensions.remote", false);
// WebAssembly without its huge reservations (16 GB of addresses a memory):
// uBlock Origin's, and the start after it was installed ended there.
user_pref("javascript.options.wasm_disable_huge_memory", true);
// No limit on how long a script runs: on the console, uBlock Origin's first
// compilation of its lists took longer than the 10 s allowed, was stopped,
// and started over at each start (its icon yellow, its popup empty).
user_pref("dom.max_script_run_time", 0);
user_pref("dom.max_chrome_script_run_time", 0);
user_pref("dom.max_ext_content_script_run_time", 0);
// WebAssembly is on: its traps (the interrupts of a worker running it among
// them), which ended the whole program on the Switch 2, go through gx now
// (gsys.c, gx_do_trap()).
user_pref("javascript.options.wasm", true);
// No new tab's page made ahead, in a process of its own: a process less of
// the 2.6 GB there is (with uBlock Origin, the start ran out of it).
user_pref("browser.newtab.preload", false);
// Back to Firefox's own values after tests (a value set here stays in the profile).
user_pref("dom.disable_open_during_load", true);
user_pref("media.autoplay.default", 1);
user_pref("browser.opaqueResponseBlocking", true);
user_pref("devtools.console.stdout.content", false);
user_pref("devtools.console.stdout.chrome", false);
user_pref("browser.dom.window.dump.enabled", false);
// Service workers on, as Firefox has them (a test had turned them off, and a
// value set from here stays in the profile).
user_pref("dom.serviceWorkers.enabled", true);
// Back to Firefox's own values after the tests of 28 Nov (a value set from here
// stays in the profile): all of SpiderMonkey's JIT, autoplay as it was.
// All of SpiderMonkey's JIT (written out: a value set from here stays in the
// profile, and tests of 28 Nov had it off).
user_pref("javascript.options.ion", true);
user_pref("javascript.options.baselinejit", true);
user_pref("javascript.options.blinterp", true);
user_pref("javascript.options.wasm_baselinejit", true);
user_pref("javascript.options.wasm_optimizingjit", true);
user_pref("media.autoplay.blocking_policy", 0);
user_pref("dom.securecontext.allowlist", "");
// Autoplay as Firefox has it (a test of 29 Nov had it on).
user_pref("media.autoplay.default", 1);
// WebGL on, as Firefox has it (a test of 1 Dec had it off).
user_pref("webgl.disabled", false);
