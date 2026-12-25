// Settings screen: a list of sections; opening one shows its options, label on
// the left and value on the right.
//
// The LAYOUT keys are the same as the web app's
// js/data/local/layoutPreferences.js, with the same names, the same factory
// defaults and — where the port draws the screen — the same effect. They are
// not preferences invented for the port: the owner already changes them in the
// web Settings screen, and their home depends on them.
//
// The values are written to <dir>/settings.txt, one key per line.
#ifndef NV_SETTINGS_H
#define NV_SETTINGS_H
#include <SDL2/SDL.h>

int  settings_start(void);
// COMING BACK to the screen within a few minutes: what the viewer left — the
// typed text, the results, the focus and the scroll — stays, and only the
// requests the last visit left pending are cleared. app.c decides which of the
// two a visit is (swapScreen).
void settings_resume(void);
// Opens straight onto the Home rows list, for the Home's "Edit home" button; Back
// from that list then leaves Settings for the Home. Call after the screen is
// started or resumed.
void settings_open_home_rows(void);

// Folder the settings are read from and written to. Call once, at startup.
void settings_dir(const char *dir);
// The active profile changed: its own file is loaded (settings.txt for profile
// 1, settings-p<N>.txt for the others). A profile with no file yet starts from
// profile 1's settings. profiles.c calls it.
void settings_set_profile(int profile);
// 1 when the active profile had no settings file on this TV when it was loaded:
// its first time here, the one moment its account blob is applied on a switch.
int  settings_profile_fresh(void);
void settings_event(const SDL_Event *e);
void settings_update(float dt, Uint32 now);
void settings_draw(Uint32 now);
int  settings_wants_exit(void);   // 1 when Back on the list of sections closes the screen
int  settings_requested_menu(void);   // LEFT on the list of sections: calls up the menu
// OK on IPTV source: 1 once, and the app opens Live TV on its source screen.
int  settings_requested_live_source(void);
void settings_shutdown(void);

// Read by the rest of the app. "Reduced animations" matters most: with it on,
// anything that animates should jump straight to the target instead of calling
// anim_spring — it is an accessibility setting, not a taste, and a screen that
// ignores it is no use to the person who turned it on.
int settings_animations_reduced(void);
// "Startup sound" (Sidebar and navigation): 1 when the opening animation plays
// its sound (intro_sound.c). On by default; local to this TV.
int settings_intro_sound(void);
// "Hold menu blur" (Posters): 1 when the hold-OK panel draws the frosted glass,
// 0 for the solid panel it had before. On by default.
int settings_hold_menu_blur(void);
// 1 for the hold ring in the logo's colours (Nuvio), 0 for the plain white sweep.
int settings_hold_ring_brand(void);
int settings_glass_tinted(void);    // local: glassStyle, 0 Dark / 1 Tinted
int settings_fps_counter(void);     // local: fpsCounter
// The panel's height (2160 on a UHD TV, 1080 otherwise), found by main.c. It
// is what unlocks the UI resolution row; 0 or 1080 keeps it at 1080p. Safe to
// call from any thread.
void settings_ui_panel_height(int h);
// The height the running surface really is (the drawable). A UI resolution
// other than this one asks to restart when focus leaves its row.
void settings_ui_running_height(int h);
int settings_fps_cap30(void);       // local: frameRateCap, 1 = 30 fps
// "Focus glow" (Posters): 1 when the focused home card gives off a faint light
// in its poster's colour. Off by default.
int settings_focus_glow(void);
// "Glow strength": the glow's opacity at full focus, 0.02..0.60 (0.14 default).
float settings_focus_glow_strength(void);
int settings_dolby_vision(void);
int settings_dolby_atmos(void);
// Which subtitle the player turns on by itself: 0 off, 1 automatic (English),
// 2 Portuguese, 3 English — the file's own track first, a download after. Read by
// tracks.c, which owns the selection.
// "Use primary profile's addons" (Account), this profile's own: 1 when a
// non-primary profile reads the primary's addon list. On by default.
int settings_use_primary_addons(void);
int settings_subtitle_pref(void);
// The same row as a lang.h index: -1 for Off, English for Automatic.
int settings_subtitle_language(void);
// 1 when a forced track in the audio's language should come on whenever the
// automatic selection turns no other subtitle on.
int settings_subtitle_forced(void);
// The preferred AUDIO language as a lang.h index, -1 for the file's default.
int settings_audio_language(void);
// The same for an anime title, the row above's value when set to follow it.
int settings_anime_audio_language(void);
// 1 when the Up next countdown plays the next episode on its own.
int settings_next_autoplay(void);
// Seconds before the end at which the Up next card appears, for an episode of
// `durationSeg` — from the fixed lead or the share-watched row, whichever is on.
double settings_next_lead(double durationSeg);
// The player's seek bar colour (fill and playhead), from the Playback row.
// For Nuvio, the ramp's last colour; a rail's knob takes gfx_seek_brand_at(span).
void settings_seek_color(float *r, float *g, float *b);
// 1 when the fill is the logo's ramp (gfx_seek_brand) rather than one colour.
int settings_seek_brand(void);
// Seconds the Up next card counts down before it plays the next episode.
int settings_next_countdown(void);
// How many episodes may play in a row without a button press before autoplay
// stops and asks "Still watching?"; 0 never asks.
int settings_still_watching(void);
// How long playback sits paused with no input before the pause overlay rises, in
// ms; 0 = the overlay is off.
int settings_pause_overlay_ms(void);
// The sources list's tabs: 0 one per addon (All, Torrentio, …), 1 one per
// version (All, Standard, Extended, …).
int settings_source_tabs_versions(void);
// Live TV (Playback → Live TV): the pause buffer's minutes, 0 = off; and whether
// resting on a channel while browsing previews it. The setter is for the
// harnesses; the screen changes them like any other row.
int  settings_live_buffer_minutes(void);
int  settings_live_preview(void);
// Live TV at all (Settings → IPTV → Live TV), off by default: off, the side
// bar has no Live TV row.
int  settings_live_enabled(void);
void settings_set_live(int bufferMinutes, int preview);
// "Automatic", "4K", "1080p" or "720p" — the displayed label, so whatever picks
// the video source shows exactly what the user chose.
const char *settings_quality(void);
// The same row as a height: the tallest picture the automatic pick should
// choose, 0 for no limit (Automatic).
int settings_quality_max_height(void);

// --- LAYOUT: home structure -------------------------------------------------
int   settings_rail_collapsed(void);     // collapseSidebar
int   settings_rail_modern(void);       // modernSidebar
int   settings_rail_modern_blur(void);  // modernSidebarBlur
int   settings_hero_on(void);        // heroSectionEnabled
int   settings_hero_trailer(void);   // local: the hero plays the focused title's trailer
int   settings_hero_trailer_delay_ms(void); // local: the rest before it starts
int   settings_hero_trailer_cw(void);   // local: trailers for Continue watching titles too
int   settings_hero_full(void);         // modernHeroFullScreenBackdropEnabled
// heroBackdropArea: with the full-screen backdrop on, whether it covers the whole
// screen (0) or is drawn whole, at its own aspect, in a band at the top-right (1).
// Local to this port — the web app has no equivalent key, so the account blob
// never touches it. Answers 0 whenever the full-screen backdrop is off.
int   settings_hero_top_band(void);     // heroBackdropArea == "Top band"
// heroBackdropScale / 100: the band's width as a fraction of the screen's. The
// height comes from the art's own aspect, so this is the whole of its size.
float settings_hero_band_scale(void);   // heroBackdropScale
float settings_hero_trailer_scale(void); // local: the trailer's band in Top band; 0 = same as the backdrop
int   settings_posters_landscape(void);  // modernLandscapePostersEnabled
int   settings_gradient_focus_classic(void); // classicFocusGradientEnabled
// The x where the content starts. Not a constant: the inset is always 104 and
// the rail adds its own 144 when it is fixed.
float settings_content_x(void);

// --- LAYOUT: labels and metadata --------------------------------------------
int   settings_labels_poster(void);     // posterLabelsEnabled
int   settings_name_addon(void);         // catalogAddonNameEnabled
int   settings_suffix_kind(void);        // catalogTypeSuffixEnabled
int   settings_hide_unreleased(void);   // hideUnreleasedContent
// Local. 1 = adult addons (manifest `behaviorHints.adult`) and adult titles
// show; 0 = they are left out of rows, search, sources and cast pages.
int   settings_adult_content(void);
int   settings_date_full(void);      // showFullReleaseDate
// homeImdbRatingsVisibility: 0 SHOW_ALL, 1 HIDE_ALL
int   settings_scores_home(void);
// discoverLocation: 0 in_search, 1 in_sidebar, 2 off
int   settings_local_discover(void);
int   settings_discover_na_search(void); // searchDiscoverEnabled (derived)

// --- LAYOUT: continue watching ----------------------------------------------
int   settings_cw_on(void);          // continueWatchingEnabled
int   settings_cw_style(void);          // 0 card, 1 wide, 2 poster
int   settings_cw_logo(void);           // local: logo in place of the title
int   settings_cw_play(void);           // local: OK on a resume card plays it
int   settings_cw_thumb_episode(void);  // useEpisodeThumbnailsInCw
int   settings_cw_blur_next(void);// blurContinueWatchingNextUp
int   settings_cw_do_episode_more_alto(void); // nextUpFromFurthestEpisode
int   settings_cw_show_unaired(void);  // showUnairedNextUp
// continueWatchingSortMode: 0 default, 1 streaming_style, 2 split_upcoming
int   settings_cw_order(void);

// --- LAYOUT: detail page (the effect lives in detail.c) ----------------------
int   settings_blur_unwatched(void); // blurUnwatchedEpisodes
int   settings_button_trailer(void);           // detailPageTrailerButtonEnabled
int   settings_meta_external(void);            // preferExternalMetaAddonDetail

// --- LAYOUT: poster focus ----------------------------------------------------
int   settings_expand_poster(void);         // focusedPosterBackdropExpandEnabled
float settings_expand_poster_delay(void);  // in seconds
int   settings_navigation_horizontal_fast(void); // fastHorizontalNavigationEnabled
// rowScrollAnchor (local): 1 when every horizontal row puts the focused card in
// its first slot on each step; 0 scrolls only as far as the card needs to fit.
int   settings_row_first_slot(void);

// --- LAYOUT: card depth ------------------------------------------------------
int   settings_depth(void);            // cardDepthEnabled
float settings_depth_border(void);      // 0..1 (cardDepthEdgeStrength/100)
float settings_depth_brightness(void);     // 0..1 (cardDepthSheenStrength/100)
float settings_depth_coverage(void);  // 0..1 (cardDepthEdgeCoverage/100)
int   settings_depth_posters(void);
int   settings_depth_cw(void);
int   settings_depth_episodes(void);
int   settings_depth_cast(void);
int   settings_depth_trailers(void);

// --- LAYOUT: item size -------------------------------------------------------
// `posterCardWidthDp` DOES set the poster's size in the modern layout. This said
// the opposite until 2026-09-07, on the grounds that
// `.home-screen-shell.home-layout-modern` redefines `--home-poster-width` to 212px
// (components.css:6662) — it does, and it loses: `buildModernHomeSizingStyle`
// writes the variable in the shell's STYLE ATTRIBUTE, and an inline custom property
// beats a stylesheet. Read off the running app at 126 dp:
//
//   style="--home-poster-width:229px;--home-poster-height:343px;
//          --home-landscape-poster-width:419px;--home-landscape-poster-height:237px;
//          --home-poster-radius:24px"
//
// and `.home-poster-card` measures 229 x 347 (the frame plus its 2px border).
// NV_CARD_W/H carry those numbers for the DEFAULT 126 dp; the preference itself is
// still not wired to them here, so a profile on another width will differ.
int   settings_width_poster_dp(void);
int   settings_radius_poster_dp(void);
float settings_radius_poster_px(void);   // radius in px (dp x 2)

// --- SETTINGS THAT COME FROM THE ACCOUNT -------------------------------------
// Applies the blob from `sync_pull_profile_settings_blob` (the `settings_json`
// object, as raw JSON text) over the local values. Returns how many options
// changed.
//
// WHY THIS EXISTS: the ~40 keys in this file (`heroSectionEnabled`,
// `continueWatchingCardStyle`, `cardDepthEnabled`, `posterCardWidthDp`...) are
// the SAME as the web app's, and the defaults here were transcribed by hand
// from the profile of whoever built the package. Without applying the blob,
// whoever installs it gets somebody else's layout instead of their own — the
// same defect art/addons.txt had.
//
// A key missing from the blob does NOT touch the option, and neither does a
// text value this app does not recognise: substituting a default would be
// inventing a choice the user never made.
//
// AND A VALUE THE ACCOUNT HAS ALREADY SAID IS NOT NEWS. What it last said is kept
// per profile (settings.account), and only a value that differs from it is taken:
// the blob is read on every start, and a change made on this TV has to survive it.
int settings_apply_blob(const char *json);
// Forgets what the account last said, so the next blob is applied whole: for the
// active profile (signing in, a profile's first time here) and for every one
// (signing out).
void settings_account_forget(void);
void settings_account_forget_all(void);

#endif
