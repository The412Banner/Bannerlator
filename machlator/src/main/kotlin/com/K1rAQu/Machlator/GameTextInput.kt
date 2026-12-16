package com.K1rAQu.Machlator

import android.content.Context
import android.text.InputType
import android.view.KeyEvent
import android.view.View
import android.view.inputmethod.BaseInputConnection
import android.view.inputmethod.EditorInfo
import android.view.inputmethod.InputConnection
import android.view.inputmethod.InputMethodManager

/**
 * An invisible view that takes the Android keyboard's input for the game (the overlay's keyboard button). Text goes
 * to the runtime as text ([MachlatorJni.nativeText]: any script, the game's text field gets it through
 * NSTextInputContext / the key event's characters), Backspace and Enter as Mac keys. Nothing is kept here: the game's
 * field is the only copy of the text.
 *
 * Keyboards that compose words (suggestions) send the word as it grows: what changed is sent at once (new letters, or
 * Backspaces for letters taken back), so the game shows the text while it is typed.
 */
class GameTextInput(ctx: Context) : View(ctx) {
    init {
        isFocusable = true
        isFocusableInTouchMode = true
    }

    /** The keyboard is open (shown by [show], until [hide] or the system closes it). */
    var shown = false
        private set

    private val imm get() = context.getSystemService(Context.INPUT_METHOD_SERVICE) as InputMethodManager

    fun show() {
        requestFocus()
        imm.restartInput(this)
        imm.showSoftInput(this, 0)
        shown = true
    }

    fun hide() {
        imm.hideSoftInputFromWindow(windowToken, 0)
        clearFocus()
        shown = false
    }

    /** The system knows whether the keyboard is up; [shown] misses one closed by a gesture or by its own button. */
    fun toggle() {
        val up = rootWindowInsets?.isVisible(android.view.WindowInsets.Type.ime()) ?: shown
        if (up && hasFocus()) hide() else show()
    }

    override fun onCheckIsTextEditor(): Boolean = true

    override fun onCreateInputConnection(outAttrs: EditorInfo): InputConnection {
        outAttrs.inputType = InputType.TYPE_CLASS_TEXT or InputType.TYPE_TEXT_FLAG_NO_SUGGESTIONS
        // No full-screen extract UI over the game in landscape; Enter is a plain action key.
        outAttrs.imeOptions = EditorInfo.IME_FLAG_NO_EXTRACT_UI or EditorInfo.IME_FLAG_NO_FULLSCREEN or
            EditorInfo.IME_ACTION_DONE
        return Connection()
    }

    override fun onKeyPreIme(keyCode: Int, event: KeyEvent): Boolean {
        // Back while the keyboard is open closes it (the system does that); remember it is gone.
        if (keyCode == KeyEvent.KEYCODE_BACK && event.action == KeyEvent.ACTION_UP) shown = false
        return super.onKeyPreIme(keyCode, event)
    }

    private inner class Connection : BaseInputConnection(this@GameTextInput, false) {
        /** The word the keyboard is composing, as already sent to the game. */
        private var composing = ""

        private fun sendKey(macKey: Int) {
            MachlatorJni.nativeKey(macKey, true)
            MachlatorJni.nativeKey(macKey, false)
        }

        /** Makes the game's text go from [from] to [to]: Backspaces past the common start, then the new rest. */
        private fun replace(from: String, to: String) {
            var common = 0
            while (common < from.length && common < to.length && from[common] == to[common]) common++
            // Code points, not UTF-16 units: a game character is a code point.
            repeat(from.codePointCount(common, from.length)) { sendKey(MAC_BACKSPACE) }
            if (common < to.length) MachlatorJni.nativeText(to.substring(common))
        }

        override fun setComposingText(text: CharSequence, newCursorPosition: Int): Boolean {
            val t = text.toString()
            replace(composing, t)
            composing = t
            return true
        }

        override fun finishComposingText(): Boolean {
            composing = ""
            return true
        }

        override fun commitText(text: CharSequence, newCursorPosition: Int): Boolean {
            val t = text.toString()
            if (t == "\n") {
                composing = ""
                sendKey(MAC_RETURN)
                return true
            }
            replace(composing, t)
            composing = ""
            return true
        }

        override fun deleteSurroundingText(beforeLength: Int, afterLength: Int): Boolean {
            if (composing.isNotEmpty()) {
                // A keyboard that deletes around its own word: take it back first.
                replace(composing, "")
                composing = ""
                return true
            }
            repeat(beforeLength.coerceIn(0, 64)) { sendKey(MAC_BACKSPACE) }
            repeat(afterLength.coerceIn(0, 64)) { sendKey(MAC_FORWARD_DELETE) }
            return true
        }

        override fun sendKeyEvent(event: KeyEvent): Boolean {
            if (event.action != KeyEvent.ACTION_DOWN) return true
            when (event.keyCode) {
                KeyEvent.KEYCODE_DEL -> sendKey(MAC_BACKSPACE)
                KeyEvent.KEYCODE_FORWARD_DEL -> sendKey(MAC_FORWARD_DELETE)
                KeyEvent.KEYCODE_ENTER, KeyEvent.KEYCODE_NUMPAD_ENTER -> sendKey(MAC_RETURN)
                KeyEvent.KEYCODE_DPAD_LEFT -> sendKey(MAC_LEFT)
                KeyEvent.KEYCODE_DPAD_RIGHT -> sendKey(MAC_RIGHT)
                KeyEvent.KEYCODE_TAB -> sendKey(MAC_TAB)
                else -> {
                    val ch = event.unicodeChar
                    if (ch > 0) MachlatorJni.nativeText(String(Character.toChars(ch)))
                }
            }
            return true
        }

        override fun performEditorAction(actionCode: Int): Boolean {
            composing = ""
            sendKey(MAC_RETURN)
            return true
        }
    }

    private companion object {
        // macOS virtual key codes (kVK_*).
        const val MAC_RETURN = 0x24
        const val MAC_TAB = 0x30
        const val MAC_BACKSPACE = 0x33
        const val MAC_FORWARD_DELETE = 0x75
        const val MAC_LEFT = 0x7B
        const val MAC_RIGHT = 0x7C
    }
}
