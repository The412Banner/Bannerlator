package com.K1rAQu.Machlator

/**
 * A release of Machlator on GitHub, as the launcher's own update needs it ([AppUpdate]). Android-free: the PC test
 * (tests/test_library/run_launcher_logic_test.py) checks the version order, which releases are refused, which one each
 * channel offers and the short notes.
 *
 * [prerelease]: a test build (GitHub's "Pre-release"), offered only to those who turned test builds on. [published]:
 * GitHub's "published_at" (ISO 8601, UTC), empty when unknown. [notes]: the first paragraph of the release's text, as
 * plain text ([summary]).
 */
class AppRelease(
    val version: String, val page: String, val url: String, val size: Long, val sha256: String,
    val prerelease: Boolean = false, val published: String = "", val notes: String = "",
) {
    class Asset(val name: String, val url: String, val size: Long, val digest: String)

    /** A release as GitHub lists it, before it is checked ([of]). */
    class Listed(val tag: String, val assets: List<Asset>, val prerelease: Boolean, val draft: Boolean,
                 val published: String = "", val body: String = "")

    companion object {
        const val REPO = "K1rAQu/Machlator"
        private const val DOWNLOADS = "https://github.com/$REPO/releases/download/"
        private const val MAX_SIZE = 512L shl 20
        private const val NOTES_MAX = 280

        /**
         * The packages a release has an APK for, with what its file name carries after the version: the app itself and
         * the same build under the package names of VARIANTS in tools/build_apk.py.
         */
        val VARIANTS = mapOf("com.K1rAQu.Machlator" to "", "com.ludashi.benchmark" to "-ludashi", "com.tencent.ig" to "-pubg")

        /** "v0.3.10" or "0.3.10" as numbers, null for anything else. */
        fun numbers(version: String): List<Int>? {
            val parts = version.removePrefix("v").split('.')
            val n = parts.mapNotNull { p -> p.takeIf { it.isNotEmpty() && it.all { c -> c in '0'..'9' } }?.toIntOrNull() }
            return n.takeIf { it.size == parts.size }
        }

        /** Whether version [a] comes after [b], by numbers (0.3.10 after 0.3.9). False when either is not a version. */
        fun newer(a: String, b: String): Boolean {
            val x = numbers(a) ?: return false
            val y = numbers(b) ?: return false
            for (i in 0 until maxOf(x.size, y.size)) {
                val d = x.getOrElse(i) { 0 }.compareTo(y.getOrElse(i) { 0 })
                if (d != 0) return d > 0
            }
            return false
        }

        /**
         * The release with tag [tag], or null when it cannot be installed from here: no version in the tag, no file
         * "Machlator-<version><variant>.apk" of this repository ([variant]: a value of [VARIANTS]), or no SHA-256 from
         * GitHub to check the download against.
         */
        fun of(tag: String, assets: List<Asset>, prerelease: Boolean = false, published: String = "", body: String = "",
               variant: String = ""): AppRelease? {
            if (numbers(tag) == null) return null
            val version = tag.removePrefix("v")
            val a = assets.firstOrNull { it.name == "Machlator-$version$variant.apk" } ?: return null
            val sha = a.digest.lowercase().removePrefix("sha256:")
            if (!Regex("[0-9a-f]{64}").matches(sha) || a.size !in 1..MAX_SIZE || !a.url.startsWith(DOWNLOADS)) return null
            return AppRelease(version, "https://github.com/$REPO/releases/tag/$tag", a.url, a.size, sha, prerelease, published, summary(body))
        }

        /**
         * The release a channel offers out of GitHub's list: the highest version that can be installed ([of]), never a
         * draft, and a test build only when [prerelease] is on. Null when none can be installed. The order of the list
         * does not matter (GitHub sorts by the date a release was made, which is not always the version order).
         * [variant]: which of its APKs is this app's ([of]).
         */
        fun pick(list: List<Listed>, prerelease: Boolean, variant: String = ""): AppRelease? {
            var best: AppRelease? = null
            for (l in list) {
                if (l.draft || (l.prerelease && !prerelease)) continue
                val r = of(l.tag, l.assets, l.prerelease, l.published, l.body, variant) ?: continue
                if (best == null || newer(r.version, best.version)) best = r
            }
            return best
        }

        /**
         * The first paragraph of a release's Markdown as plain text, at most [NOTES_MAX] characters (cut at a word, with
         * "…"). Headings are skipped; emphasis, inline code and link targets are dropped, the link text stays.
         */
        fun summary(body: String): String {
            val lines = body.replace("\r", "").split('\n')
            val para = ArrayList<String>()
            for (raw in lines) {
                val line = raw.trim()
                if (line.isEmpty()) { if (para.isNotEmpty()) break else continue }
                if (line.startsWith("#") || line.startsWith("<!--") || line.matches(Regex("[-*_=]{3,}"))) {
                    if (para.isNotEmpty()) break else continue
                }
                para += line.removePrefix("> ").removePrefix("- ").removePrefix("* ")
            }
            var t = para.joinToString(" ")
            t = t.replace(Regex("!?\\[([^\\]]*)]\\([^)]*\\)"), "$1")
            t = t.replace("**", "").replace("__", "").replace("`", "")
            t = t.replace(Regex("\\s+"), " ").trim()
            if (t.length <= NOTES_MAX) return t
            val cut = t.substring(0, NOTES_MAX)
            val sp = cut.lastIndexOf(' ')
            return (if (sp > NOTES_MAX / 2) cut.substring(0, sp) else cut).trimEnd(',', ';', ':', ' ', '.') + "…"
        }
    }
}
