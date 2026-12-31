// VR tab (VR mode, or LARECOMP_SHOW_VR_TAB=1): the VR options of runtime/vr_settings.h, saved in larecomp.ini.
// An option set by an environment variable (LARECOMP_VR_EDGE, ...) is greyed out and says so; one whose change can't reach
// the running VR code yet says "Applies After Restart" (a relaunch for the refresh rate). docs/af/VR_SETTINGS.md.
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "imgui.h"
#include "i18n.h"
#include "option_rows.h"

extern "C" {
#include "../settings.h"
#include "../vr_settings.h"
bool xr_wanted(void) __attribute__((weak));  // (VR builds only)
bool xr_input_touch(void) __attribute__((weak));  // (VR builds only: Touch controllers in use)
bool edge_fade_on(void) __attribute__((weak));  // (VR builds only: Table Edge is Fade, the environment's too)
bool xr_late_on(void) __attribute__((weak));  // (VR builds only: the head correction, the Steam Frame's Reprojection)
int xr_bfi_state(void) __attribute__((weak));  // (VR builds only: Black Frame Insertion off, flashing, waiting for 120 Hz, waiting at 30 FPS)
}

extern "C" bool vr_tab_visible(void) {
    static int force = -1;
    if (force < 0) force = getenv("LARECOMP_SHOW_VR_TAB") && atoi(getenv("LARECOMP_SHOW_VR_TAB")) != 0;
    return force || (xr_wanted && xr_wanted());
}

// The row's description with how a change takes effect, or why the row can't be changed: the text goes through L() as a
// whole, so a translation of the base text alone isn't used (the VR tab is English for now, like the rest of its text).
static const char *desc(VrOpt o, const char *base) {
    static char buf[4][512];
    static int n;
    char *b = buf[n++ & 3];
    if (vr_opt_overridden(o))
        snprintf(b, 512, "%s %s %s", L(base), L("Set by"), vr_opt_env(o));
    else if (!vr_opt_live(o))
        snprintf(b, 512, "%s %s", L(base), o == VRO_REFRESH ? L("Applies After Relaunch.") : L("Applies After Restart."));
    else
        return base;
    if (vr_opt_overridden(o)) snprintf(b + strlen(b), 512 - strlen(b), " %s", L("in the launch environment."));
    return b;
}
// (the row after is greyed out when the environment sets it)
static void grey(VrOpt o) {
    if (vr_opt_overridden(o)) opt_disable_next();
}
static void changed(VrOpt o) {
    settings_save();
    vr_settings_changed(o);
}

extern "C" void vr_tab_draw(float scale) {
    VrSettings &v = g_settings.vr;
    vr_settings_sync_rig();  // Height, Distance, Size and Tilt are the rig's: a controller change shows here
    opt_begin("##vr", scale);

    opt_section("Display");
    grey(VRO_REFRESH);
    if (opt_choice("Refresh Rate", &v.refresh, g_vr_refresh_names, VRS_N_REFRESH, VRS_REFRESH_120,
                   desc(VRO_REFRESH, v.refresh == VRS_REFRESH_90_60
                                         ? "Plays at 60 FPS on a 90 Hz display. Motion is less even because frames alternate "
                                           "between one and two refreshes. For testing."
                                         : "The headset's refresh rate, and with it the game's frame rate: 120 Hz plays at "
                                           "60 FPS. 90 Hz plays at 30 FPS and asks less of the GPU.")))
        changed(VRO_REFRESH);

    opt_section("Controls");
    grey(VRO_LAYOUT);
    if (opt_choice("Controller Layout", &v.layout, g_vr_layout_names, VRS_N_LAYOUT, VRS_LAYOUT_SWITCH,
                   desc(VRO_LAYOUT, "Switch puts every button where a Switch Pro Controller has it. Comfort puts the sword "
                                    "on the right trigger and the shield on the left.")))
        changed(VRO_LAYOUT);
    grey(VRO_TURN);
    if (opt_choice("Turning", &v.turn, g_vr_turn_names, VRS_N_TURN, VRS_TURN_SMOOTH,
                   desc(VRO_TURN, "Smooth turns the table as you push the right stick sideways. Snap turns it in 45\xC2\xB0 steps "
                                  "behind a blink. Click both sticks to reset the view. Hold them for 2 seconds to reset the table too.")))
        changed(VRO_TURN);
    // (the Controls tab's setting: xr_input.c reads it live)
    opt_toggle("Buttons Match Labels", &g_settings.face_by_label, false,
               xr_input_touch && xr_input_touch()
                   ? "The right controller's A and B work as printed on them. Off matches the Switch's button positions."
                   : "The Frame controllers' A, B, X and Y work as printed on them. Off matches the Switch's button positions.");
    grey(VRO_POINTER_HAND);
    if (opt_choice("Pointer Hand", &v.pointer_hand, g_vr_hand_names, VRS_N_HAND, VRS_HAND_RIGHT,
                   desc(VRO_POINTER_HAND, "The controller that points at this menu. Pull its trigger to click, push the "
                                          "right stick to scroll.")))
        changed(VRO_POINTER_HAND);

    opt_section("Table");
    grey(VRO_FOLLOW);
    if (opt_choice("Follow Mode", &v.follow, g_vr_follow_names, VRS_N_FOLLOW, VRS_FOLLOW_SMOOTH,
                   desc(VRO_FOLLOW, "How the table follows the game's camera. Smooth glides after it, Room holds still until "
                                    "the camera changes room, Fixed never moves.")))
        changed(VRO_FOLLOW);
    grey(VRO_HEIGHT);
    if (opt_int("Height", &v.height_cm, -50, 40, 5, 0, "%+d cm", desc(VRO_HEIGHT, "How high the table stands.")))
        changed(VRO_HEIGHT);
    grey(VRO_DIST);
    if (opt_int("Distance", &v.dist_cm, 60, 300, 10, 80, "%d cm", desc(VRO_DIST, "How far away the table stands.")))
        changed(VRO_DIST);
    grey(VRO_SIZE);
    if (opt_int("Size", &v.size_pct, 40, 300, 10, 100, "%d%%", desc(VRO_SIZE, "How big the table is.")))
        changed(VRO_SIZE);
    grey(VRO_TILT);
    if (opt_int("Tilt", &v.tilt_deg, 0, 50, 5, 30, "%+d\xC2\xB0", desc(VRO_TILT, "How far the table leans toward you.")))
        changed(VRO_TILT);
    if (!vr_opt_live(VRO_RECENTRE)) opt_disable_next();
    if (opt_button("Recentre Table", "Puts the table in front of you again.")) vr_settings_recentre();

    opt_section("Edge");
    grey(VRO_EDGE);
    if (opt_choice("Table Edge", &v.edge, g_vr_edge_names, VRS_N_EDGE, VRS_EDGE_OFF,
                   desc(VRO_EDGE, "What fills the space past the world. Fade softens the world into darkness around Link, "
                                  "Passthrough shows your room.")))
        changed(VRO_EDGE);
    {
        bool fade = edge_fade_on ? edge_fade_on() : v.edge == VRS_EDGE_FADE;
        int def = vr_fade_default_pct(), max = vr_fade_max_pct();
        int pct = v.fade_distance ? v.fade_distance : def;
        if (pct > max) pct = max;
        opt_child_begin(fade);
        if (vr_opt_overridden(VRO_FADE)) opt_disable_next();
        else if (!fade) opt_disable_next(), opt_needs_next("Table Edge", "Fade");
        if (opt_int("Fade Distance", &pct, VRS_FADE_MIN, max, VRS_FADE_STEP, def, "%d%%",
                    desc(VRO_FADE, "How far out the world fades to black, as far as the game can draw at full speed."))) {
            v.fade_distance = pct == def ? 0 : pct;  // (back on the default: not set, the fade as it is)
            changed(VRO_FADE);
        }
        opt_child_end();
    }
    grey(VRO_SCENE);
    if (opt_choice("Surroundings", &v.scene, g_vr_scene_names, VRS_N_SCENE, VRS_SCENE_OFF,
                   desc(VRO_SCENE, "Shows the world around the table. Full goes as far as the game can draw at full speed.")))
        changed(VRO_SCENE);

    opt_section("Picture");
    grey(VRO_AA);
    if (opt_choice("Anti-aliasing", &v.aa, g_vr_aa_names, VRS_N_AA, VRS_AA_DEFAULT,
                   desc(VRO_AA, "Smooths jagged edges. FXAA is quicker, SMAA keeps textures sharper. Both cost GPU time.")))
        changed(VRO_AA);
    grey(VRO_UPSCALE);
    if (opt_choice("Upscaler", &v.upscale, g_vr_up_names, VRS_N_UP, VRS_UP_PLAIN,
                   desc(VRO_UPSCALE, "How the picture is scaled up when Dynamic Resolution renders it smaller. AMD FSR 1 "
                                     "sharpens edges as it scales and costs GPU time, Bilinear is plain and soft.")))
        changed(VRO_UPSCALE);
    // (Black Frame Insertion, armed at 120 Hz, shows nothing on the refreshes Reprojection would redraw:
    // xr_reproj_mode)
    int bfi = xr_bfi_state ? xr_bfi_state() : 0;
    char note[512];
    const bool late = xr_late_on && xr_late_on();
    if (late)
        snprintf(note, sizeof note, "%s",
                 "Moves the picture to where your head is on every refresh, so the world stays still when you move your head. "
                 "Rotation follows your head's turn, Full also its position, Full + Follow also the table following Link.");
    else snprintf(note, sizeof note, "%s%s",
             "Redraws the picture for where your head is on the refreshes between game frames, so the world stays still when "
             "you move your head. Full also follows your head's position, Full + Follow also the table following Link. Costs "
             "GPU time.",
             v.reproj != VRS_RS_OFF && (bfi == 1 || bfi == 3) ? " Off while Black Frame Insertion is on." : "");
    grey(VRO_REPROJ);
    if (opt_choice("Reprojection", &v.reproj, g_vr_rs_names, VRS_N_RS, VRS_RS_DEFAULT, desc(VRO_REPROJ, note)))
        changed(VRO_REPROJ);
    grey(VRO_INBETWEEN);
    if (late && !vr_opt_overridden(VRO_INBETWEEN)) opt_disable_next();  // (every refresh has its picture already)
    if (opt_toggle("In-between Frames", &v.inbetween, VRS_INBETWEEN_DEFAULT,
                   desc(VRO_INBETWEEN, late ? "Not used here: Reprojection gives every refresh its own picture." :
                                       "Draws the world again for where your head is on the refreshes between game frames, "
                                       "so it stays still and sharp when you move your head. Used only where the GPU has time "
                                       "for it; elsewhere Reprojection or Black Frame Insertion acts. Costs GPU "
                                       "time.")))
        changed(VRO_INBETWEEN);
    snprintf(note, sizeof note, "%s%s",
             "Shows each game frame for one refresh and black for the next, so moving your head doesn't double the picture. "
             "The picture is darker.", bfi == 2 ? " Waiting for 120 Hz at 60 FPS." : bfi == 3 ? " Waiting while the game runs at 30 FPS."
             : bfi == 4 ? " In-between Frames fill the black refreshes here." : "");
    grey(VRO_BFI);
    if (opt_toggle("Black Frame Insertion", &v.bfi, false, desc(VRO_BFI, note)))
        changed(VRO_BFI);

    opt_section("Performance");
    grey(VRO_FOVEATION);
    if (opt_choice("Foveation", &v.foveation, g_vr_fov_names, VRS_N_FOV, VRS_FOV_HIGH,
                   desc(VRO_FOVEATION, "Follows your eyes and draws what you aren't looking at in less detail. Higher levels save "
                                       "more GPU time. Without eye tracking it draws everything in full detail.")))
        changed(VRO_FOVEATION);
    grey(VRO_DYNRES);
    if (opt_toggle("Dynamic Resolution", &v.dynres, true,
                   desc(VRO_DYNRES, "Lowers the resolution when the GPU can't keep up and raises it again when it can.")))
        changed(VRO_DYNRES);

    opt_section("Menu Panel");
    {
        bool over = vr_opt_overridden(VRO_HUD_DIST);
        if (over) opt_disable_next();
        if (opt_slider("Panel Distance", &v.hud_dist, 0.8f, 4.0f, 0.1f, 2.0f, "%.1f m",
                       desc(VRO_HUD_DIST, "How far away the HUD and menus float.")))
            changed(VRO_HUD_DIST);
        if (over) opt_disable_next();
        if (opt_slider("Panel Width", &v.hud_width, 0.6f, 4.0f, 0.1f, 2.2f, "%.1f m",
                       desc(VRO_HUD_WIDTH, "How wide the HUD and menus are.")))
            changed(VRO_HUD_WIDTH);
    }

    opt_end();
}
