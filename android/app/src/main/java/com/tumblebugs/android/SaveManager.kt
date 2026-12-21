package com.tumblebugs.android

import android.content.Context
import android.net.Uri
import java.io.BufferedInputStream
import java.io.BufferedOutputStream
import java.io.File
import java.io.FileInputStream
import java.io.FileOutputStream
import java.util.zip.ZipEntry
import java.util.zip.ZipInputStream
import java.util.zip.ZipOutputStream

class SaveManager(private val context: Context) {

    val saveDir: File
        get() = File(context.filesDir, "saves").apply { mkdirs() }

    val bootLogFile: File
        get() = File(saveDir, "boot.log")

    data class SaveSummary(
        val fileCount: Int,
        val totalBytes: Long,
        val hasProgressXml: Boolean,
        val hasConfigXml: Boolean
    )

    fun summarize(): SaveSummary {
        val root = saveDir
        val files = root.walkTopDown().filter { it.isFile && it.name != "boot.log" }.toList()
        val hasProgress = files.any { it.name.equals("Tumblebugs.xml", ignoreCase = true) }
        val hasConfig = files.any { it.name.equals("TBConfig.xml", ignoreCase = true) }
        return SaveSummary(
            fileCount = files.size,
            totalBytes = files.sumOf { it.length() },
            hasProgressXml = hasProgress,
            hasConfigXml = hasConfig
        )
    }

    fun exportToZip(destUri: Uri): Result<Int> = runCatching {
        val root = saveDir
        val files = root.walkTopDown().filter { it.isFile && it.name != "boot.log" }.toList()
        var count = 0
        context.contentResolver.openOutputStream(destUri)?.use { rawOut ->
            ZipOutputStream(BufferedOutputStream(rawOut)).use { zos ->
                for (f in files) {
                    val rel = f.relativeTo(root).path.replace('\\', '/')
                    zos.putNextEntry(ZipEntry(rel))
                    FileInputStream(f).use { it.copyTo(zos) }
                    zos.closeEntry()
                    count++
                }
            }
        } ?: error("Cannot open destination URI for writing")
        count
    }

    fun importFromZip(srcUri: Uri): Result<Int> = runCatching {
        val root = saveDir
        val rootCanon = root.canonicalFile
        var count = 0
        context.contentResolver.openInputStream(srcUri)?.use { rawIn ->
            ZipInputStream(BufferedInputStream(rawIn)).use { zis ->
                var entry = zis.nextEntry
                while (entry != null) {
                    val name = entry.name.replace('\\', '/').trimStart('/')
                    if (!entry.isDirectory && name.isNotEmpty() && !name.contains("..")) {
                        val outFile = File(rootCanon, name).canonicalFile
                        if (outFile.path.startsWith(rootCanon.path + File.separator)) {
                            outFile.parentFile?.mkdirs()
                            FileOutputStream(outFile).use { zis.copyTo(it) }
                            count++
                        }
                    }
                    zis.closeEntry()
                    entry = zis.nextEntry
                }
            }
        } ?: error("Cannot open backup ZIP URI for reading")
        count
    }

    fun resetSaves(): Int {
        val root = saveDir
        val targets = root.walkBottomUp().filter { it != root && it.name != "boot.log" }.toList()
        var deleted = 0
        for (f in targets) {
            if (f.delete()) deleted++
        }
        return deleted
    }

    fun readBootLogTail(maxChars: Int = 8000): String {
        val f = bootLogFile
        if (!f.exists()) return "(No boot.log yet)"
        return runCatching {
            val text = f.readText()
            if (text.length <= maxChars) text else "...\n" + text.takeLast(maxChars)
        }.getOrElse { "Error reading boot.log: ${it.message}" }
    }
}
