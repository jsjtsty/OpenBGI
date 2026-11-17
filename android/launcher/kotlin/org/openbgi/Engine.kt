package org.openbgi

import java.io.File

object Engine {
    init {
        System.loadLibrary("SDL3")
        System.loadLibrary("main")
    }

    @JvmStatic
    external fun nativeVersion(): String

    @JvmStatic
    external fun nativeDetect(dir: String): Array<String>?

    @JvmStatic
    external fun nativeProbe(dir: String): Array<String>

    val version: String
        get() = nativeVersion()

    fun detect(dir: String): DetectedGame? {
        val res = nativeDetect(dir) ?: return null
        if (res.size < 2) return null
        return DetectedGame(id = res[0], name = res[1])
    }

    private fun archiveFormats(dir: String): List<String> {
        val files = File(dir).listFiles() ?: return emptyList()
        val formats = sortedSetOf<String>()
        val buf = ByteArray(12)
        for (file in files) {
            if (!file.isFile || !file.extension.equals("arc", ignoreCase = true)) continue
            val n = runCatching { file.inputStream().use { it.read(buf) } }.getOrDefault(-1)
            if (n < 12) {
                formats.add("Unknown")
                continue
            }
            when (String(buf, Charsets.US_ASCII)) {
                "PackFile    " -> formats.add("PackFile")
                "BURIKO ARC20" -> formats.add("BURIKO ARC20")
                else -> formats.add("Unknown")
            }
        }
        return formats.toList()
    }

    fun probe(dir: String): ProbeInfo {
        val r = nativeProbe(dir)
        return ProbeInfo(
            ok = r.getOrNull(0) == "1",
            complete = r.getOrNull(1) == "1",
            arcsFound = r.getOrNull(2)?.toIntOrNull() ?: 0,
            archiveFormats = archiveFormats(dir),
            hasScPatch = r.getOrNull(3) == "1",
            gameID = r.getOrNull(4) ?: "",
            gameName = r.getOrNull(5) ?: "",
            missing = r.getOrNull(6) ?: "",
            message = r.getOrNull(7) ?: ""
        )
    }
}
