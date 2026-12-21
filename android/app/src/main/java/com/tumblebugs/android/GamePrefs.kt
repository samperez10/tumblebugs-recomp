package com.tumblebugs.android

import android.content.Context
import android.content.SharedPreferences

enum class AimMode(val key: String, val label: String, val desc: String) {
    SMART_AIM_RELEASE(
        "smart_aim",
        "Smart Aim & Release",
        "Tap to fire instantly; hold & drag to aim smoothly, release to fire (Recommended)"
    ),
    INSTANT_TAP(
        "instant_tap",
        "Instant Tap",
        "Every touch immediately aims and fires at your finger"
    ),
    AIM_PLUS_FIRE(
        "aim_fire",
        "Aim + Dedicated FIRE",
        "Drag playfield to aim; tap the dedicated FIRE button to shoot"
    );

    companion object {
        fun fromKey(k: String?): AimMode = values().firstOrNull { it.key == k } ?: SMART_AIM_RELEASE
    }
}

enum class AspectMode(val key: String, val label: String) {
    CRISP_4_3_SIDEBARS("4_3_sidebars", "4:3 Crisp + Sidebars"),
    FULLSCREEN_FILL("fullscreen_fill", "Fullscreen Fill");

    companion object {
        fun fromKey(k: String?): AspectMode = values().firstOrNull { it.key == k } ?: CRISP_4_3_SIDEBARS
    }
}

enum class Handedness(val key: String, val label: String) {
    RIGHT_HANDED("right", "Right-Handed"),
    LEFT_HANDED("left", "Left-Handed");

    companion object {
        fun fromKey(k: String?): Handedness = values().firstOrNull { it.key == k } ?: RIGHT_HANDED
    }
}

enum class FingerOffset(val key: String, val label: String, val offsetDp: Float) {
    NONE("none", "None (0 dp)", 0f),
    SMALL("small", "Small (22 dp)", 22f),
    MEDIUM("medium", "Medium (38 dp)", 38f);

    companion object {
        fun fromKey(k: String?): FingerOffset = values().firstOrNull { it.key == k } ?: SMALL
    }
}

class GamePrefs(context: Context) {
    private val prefs: SharedPreferences =
        context.getSharedPreferences("tumblebugs_prefs", Context.MODE_PRIVATE)

    var aimMode: AimMode
        get() = AimMode.fromKey(prefs.getString("aim_mode", AimMode.SMART_AIM_RELEASE.key))
        set(v) = prefs.edit().putString("aim_mode", v.key).apply()

    var aspectMode: AspectMode
        get() = AspectMode.fromKey(prefs.getString("aspect_mode", AspectMode.CRISP_4_3_SIDEBARS.key))
        set(v) = prefs.edit().putString("aspect_mode", v.key).apply()

    var handedness: Handedness
        get() = Handedness.fromKey(prefs.getString("handedness", Handedness.RIGHT_HANDED.key))
        set(v) = prefs.edit().putString("handedness", v.key).apply()

    var fingerOffset: FingerOffset
        get() = FingerOffset.fromKey(prefs.getString("finger_offset", FingerOffset.SMALL.key))
        set(v) = prefs.edit().putString("finger_offset", v.key).apply()

    var showAimGuide: Boolean
        get() = prefs.getBoolean("show_aim_guide", true)
        set(v) = prefs.edit().putBoolean("show_aim_guide", v).apply()

    var twoFingerSwap: Boolean
        get() = prefs.getBoolean("two_finger_swap", true)
        set(v) = prefs.edit().putBoolean("two_finger_swap", v).apply()

    var hudOpacity: Int
        get() = prefs.getInt("hud_opacity", 75).coerceIn(25, 100)
        set(v) = prefs.edit().putInt("hud_opacity", v.coerceIn(25, 100)).apply()

    var hapticsEnabled: Boolean
        get() = prefs.getBoolean("haptics", true)
        set(v) = prefs.edit().putBoolean("haptics", v).apply()
}
