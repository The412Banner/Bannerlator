package com.K1rAQu.Machlator

/**
 * What a tap and the cross on a download's card do, and what becomes of the download when its worker ends. Kept free
 * of Android so the PC test (tests/test_library/run_store_logic_test.py) checks every case.
 *
 * A download at work (PREPARING, RUNNING) cannot stop at once: the worker ends at its next chunk or file. Until then
 * the card says "Pausing…" or "Cancelling…" and further taps do nothing, so a second tap never undoes the first.
 */
object DownloadControl {
    enum class Phase { QUEUED, PREPARING, RUNNING, PAUSED, FAILED }
    enum class Tap { PAUSE, RESUME, NONE }
    enum class Cross { DISCARD_NOW, STOP_THEN_DISCARD, NONE }
    enum class After { KEEP, DISCARD, INSTALLED }

    fun working(p: Phase) = p == Phase.RUNNING || p == Phase.PREPARING

    /** A tap on the card. [stopping]: a pause was asked and the worker has not ended yet; [discarding]: a cancel was. */
    fun tap(p: Phase, stopping: Boolean, discarding: Boolean): Tap = when {
        discarding || (stopping && working(p)) -> Tap.NONE
        working(p) || p == Phase.QUEUED -> Tap.PAUSE
        else -> Tap.RESUME
    }

    /** The cross: a download that is not at work goes now; one at work is stopped first and then goes. */
    fun cross(p: Phase, discarding: Boolean): Cross = when {
        discarding -> Cross.NONE
        working(p) -> Cross.STOP_THEN_DISCARD
        else -> Cross.DISCARD_NOW
    }

    /** The worker ended; [installed]: the game was installed (then a cancel that came too late does not delete it). */
    fun afterWorker(installed: Boolean, discarding: Boolean): After = when {
        installed -> After.INSTALLED
        discarding -> After.DISCARD
        else -> After.KEEP
    }

    /**
     * Which files a cancelled download deletes, as paths inside its folder. [planned]: the files the store's list names
     * (null when the list is not loaded); [createdByDownload]: the folder did not exist before the download made it,
     * null when that is not known (a download recorded by a version before 0.2.19: its folder is the one the launcher
     * named after the game, and the dialog says the whole folder goes). Returns null for "the whole folder", else the
     * files of the store's list: never anything else in a folder that was there before.
     */
    fun filesToDelete(planned: List<String>?, createdByDownload: Boolean?): List<String>? = when {
        createdByDownload == true -> null
        planned != null -> planned.filter { it.isNotEmpty() && !it.startsWith("/") && it.split('/').none { s -> s == ".." } }
        createdByDownload == null -> null
        else -> emptyList()
    }
}
