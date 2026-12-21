package com.tumblebugs.android

import android.content.Context
import android.text.InputType
import android.util.AttributeSet
import android.view.KeyEvent
import android.view.SurfaceView
import android.view.inputmethod.BaseInputConnection
import android.view.inputmethod.EditorInfo
import android.view.inputmethod.InputConnection

/**
 * Fullscreen SurfaceView that acts directly as an Android IME text target
 * when an in-game guiEdit field (e.g. player profile name) has focus.
 * Streams characters, backspace, and Done/Enter straight into Tumblebugs
 * without any intermediate dialog or duplicate EditText.
 */
class GameSurfaceView @JvmOverloads constructor(
    context: Context,
    attrs: AttributeSet? = null
) : SurfaceView(context, attrs) {

    var onImeChar: ((Int) -> Unit)? = null
    var onImeBackspace: (() -> Unit)? = null
    var onImeEnter: (() -> Unit)? = null

    init {
        isFocusable = true
        isFocusableInTouchMode = true
    }

    override fun onCheckIsTextEditor(): Boolean = true

    override fun onCreateInputConnection(outAttrs: EditorInfo): InputConnection {
        outAttrs.inputType =
            InputType.TYPE_CLASS_TEXT or
                InputType.TYPE_TEXT_VARIATION_VISIBLE_PASSWORD or
                InputType.TYPE_TEXT_FLAG_NO_SUGGESTIONS
        outAttrs.imeOptions =
            EditorInfo.IME_ACTION_DONE or
                EditorInfo.IME_FLAG_NO_EXTRACT_UI or
                EditorInfo.IME_FLAG_NO_FULLSCREEN

        return object : BaseInputConnection(this, false) {
            override fun commitText(text: CharSequence?, newCursorPosition: Int): Boolean {
                if (text != null) {
                    for (i in 0 until text.length) {
                        val c = text[i]
                        if (c == '\n') {
                            onImeEnter?.invoke()
                        } else if (c.code in 32..126) {
                            onImeChar?.invoke(c.code)
                        }
                    }
                }
                return true
            }

            override fun deleteSurroundingText(beforeLength: Int, afterLength: Int): Boolean {
                val count = beforeLength.coerceIn(1, 16)
                repeat(count) { onImeBackspace?.invoke() }
                return true
            }

            override fun performEditorAction(actionCode: Int): Boolean {
                onImeEnter?.invoke()
                return true
            }

            override fun sendKeyEvent(event: KeyEvent?): Boolean {
                if (event != null && event.action == KeyEvent.ACTION_DOWN) {
                    when (event.keyCode) {
                        KeyEvent.KEYCODE_DEL -> {
                            onImeBackspace?.invoke()
                            return true
                        }
                        KeyEvent.KEYCODE_ENTER -> {
                            onImeEnter?.invoke()
                            return true
                        }
                        else -> {
                            val ch = event.unicodeChar
                            if (ch in 32..126) {
                                onImeChar?.invoke(ch)
                                return true
                            }
                        }
                    }
                }
                return super.sendKeyEvent(event)
            }
        }
    }
}
