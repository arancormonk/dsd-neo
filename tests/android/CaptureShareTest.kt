// SPDX-License-Identifier: GPL-3.0-or-later
package io.github.arancormonk.dsdneo

import android.content.Context
import android.content.Intent
import android.net.Uri
import android.system.Os
import androidx.core.content.FileProvider
import java.io.File
import java.nio.file.Files

// #940: sharing an I/Q capture. Both files of a capture pair, as the store selected them, straight from its folder
// through the captures' own provider: one SEND_MULTIPLE with both URIs in the stream list and in the clip, read access
// only, no copy. Anything else at those paths (outside the roots, links, other names, a file changed since) is refused.

private val scratch: File = Files.createTempDirectory("dsd-capture-share").toRealPath().toFile()

/** An app whose shared and internal storage are folders under [scratch]; shared storage may be away (null). */
private class App(private val external: File?) : Context() {
    override val filesDir = File(scratch, "internal/files").apply { mkdirs() }
    override val cacheDir = File(scratch, "internal/cache").apply { mkdirs() }

    override fun getExternalFilesDir(type: String?): File? = external
}

private val sharedFiles = File(scratch, "storage/Android/data/io.github.arancormonk.dsdneo/files").apply { mkdirs() }
private var serial = 0

/** A capture pair in [root], in a capture folder of its own. */
private fun capture(root: File, folder: String = "20261220-101500Z-${++serial}"): Array<String> {
    val dir = File(root, folder).apply { mkdirs() }
    val data = File(dir, "dsdneo_20261220_101500Z.iq").apply { writeBytes(ByteArray(4000) { it.toByte() }) }
    val sidecar = File(dir, "dsdneo_20261220_101500Z.iq.json").apply { writeText("{\"version\": 1}") }
    return arrayOf(data.path, sidecar.path)
}

private fun selected(paths: Array<String>): LongArray = paths.flatMap { path ->
    val stat = Os.lstat(path)
    listOf(stat.st_size, stat.st_mtim.tv_sec, stat.st_mtim.tv_nsec, stat.st_dev, stat.st_ino)
}.toLongArray()

private fun offeredFile(uri: Uri): File = File(uri.toString().removePrefix("content://io.github.arancormonk.dsdneo.captures"))

private fun rootsAreBesideTheRecordingRoots() {
    val roots = CaptureShare.roots(App(sharedFiles)).toList()
    check(roots == listOf(
        File(sharedFiles, "IQ-captures").path,
        File(scratch, "internal/files/IQ-captures").path,
        File(sharedFiles, "I-Q captures").path,
        File(scratch, "internal/files/I-Q captures").path,
    )) {
        "shared storage first, internal storage next, beside Call recordings, then the earlier build's folders: $roots"
    }
    val recordings = RecordingShare.roots(App(sharedFiles)).map { File(it).parent }
    check(roots.map { File(it).parent } == recordings + recordings) { "the same folders as the call recordings: $recordings" }
}

private fun aShareOffersBothFilesReadOnlyWithoutACopy() {
    val app = App(sharedFiles)
    val roots = CaptureShare.roots(app).map(::File)
    val paths = capture(roots[0])
    check(CaptureShare.offer(app, paths, selected(paths), "I/Q capture")) { "a share answers that its chooser started" }
    check(app.started.size == 1) { "one chooser" }
    val chooser = app.started[0]
    check(chooser.action == Intent.ACTION_CHOOSER && chooser.flags and Intent.FLAG_ACTIVITY_NEW_TASK != 0) {
        "the user picks the app, from the application context"
    }
    check(chooser.flags and Intent.FLAG_GRANT_READ_URI_PERMISSION != 0) { "the chooser carries the read grant" }
    val send = chooser.extras[Intent.EXTRA_INTENT] as Intent
    check(send.action == Intent.ACTION_SEND_MULTIPLE && send.type == "application/octet-stream") { "both files, as bytes" }
    val list = send.extras[Intent.EXTRA_STREAM] as? ArrayList<*> ?: error("the stream extra is a list")
    check(list.all { it is Uri }) { "every stream is a URI: $list" }
    val streams = list.filterIsInstance<Uri>()
    check(streams.map(::offeredFile).map(File::getPath) == paths.toList()) {
        "the stream list names the data file, then the sidecar, themselves, through the captures' provider: $streams"
    }
    val clip = send.clipData ?: error("a clip")
    check(clip.itemCount == 2 && (0 until clip.itemCount).map { clip.getItemAt(it).uri } == streams) {
        "both URIs are in the clip, so the grant covers each"
    }
    check(send.flags and Intent.FLAG_GRANT_READ_URI_PERMISSION != 0) { "read access is granted" }
    check(send.flags and Intent.FLAG_GRANT_WRITE_URI_PERMISSION == 0 &&
        chooser.flags and Intent.FLAG_GRANT_WRITE_URI_PERMISSION == 0) { "write access never is" }
    check(send.extras[Intent.EXTRA_SUBJECT] == "I/Q capture") { "titled" }
    check(!File(app.cacheDir, "recording-shares").exists()) { "nothing is copied" }

    val internal = capture(roots[1])
    check(CaptureShare.offer(app, internal, selected(internal), "I/Q capture")) { "a capture in internal storage too" }
    val legacy = capture(roots[2])
    check(CaptureShare.offer(app, legacy, selected(legacy), "I/Q capture")) { "and one an earlier build left in I-Q captures" }
}

private fun anythingButTheSelectedPairIsRefused() {
    val app = App(sharedFiles)
    val roots = CaptureShare.roots(app).map(::File)
    val good = capture(roots[0])
    val recordingsRoot = File(RecordingShare.roots(app)[0])
    val cases = mutableListOf<Pair<String, Pair<Array<String>, LongArray>>>()
    fun case(what: String, paths: Array<String>, selected: LongArray = selected(paths)) {
        cases += what to (paths to selected)
    }
    case("a pair outside the roots", capture(File(scratch, "internal/files/imports")))
    case("a pair among the call recordings", capture(recordingsRoot))
    case("a pair one folder too deep", capture(File(roots[0], "20261220-101500Z-90")))
    case("a folder that is no capture folder", capture(roots[0], "holiday"))
    case("the files swapped", good.reversedArray())
    case("one file", arrayOf(good[0]), selected(good).copyOf(5))
    case("no inspected devices and inodes", good, selected(good).let { all -> good.indices.flatMap { i -> (0 until 3).map { all[i * 5 + it] } }.toLongArray() })
    case("a relative path", arrayOf("IQ-captures/x/dsdneo_20261220_101500Z.iq", "IQ-captures/x/dsdneo_20261220_101500Z.iq.json"), LongArray(10))
    val stale = capture(roots[0])
    val staleSelected = selected(stale)
    File(stale[0]).writeBytes(ByteArray(4001))
    case("a data file changed since it was selected", stale, staleSelected)
    val gone = capture(roots[0])
    val goneSelected = selected(gone)
    File(gone[1]).delete()
    case("a sidecar gone since it was selected", gone, goneSelected)
    // Another file in its place since the inspection, the same size and time: only the inode tells.
    val swapped = capture(roots[0])
    val swappedSelected = selected(swapped)
    val swappedTime = Files.getLastModifiedTime(File(swapped[1]).toPath())
    val replacement = File(File(swapped[1]).parentFile, "replacement").apply { writeBytes(File(swapped[1]).readBytes()) }
    Files.setLastModifiedTime(replacement.toPath(), swappedTime)
    Files.move(replacement.toPath(), File(swapped[1]).toPath(), java.nio.file.StandardCopyOption.REPLACE_EXISTING)
    case("a sidecar replaced in place since its inspection", swapped, swappedSelected)
    val other = capture(roots[0])
    val renamed = File(File(other[0]).parentFile, "dsdneo_20261220_101501Z.iq.json")
    File(other[1]).renameTo(renamed)
    case("a sidecar of another name", arrayOf(other[0], renamed.path))
    val linked = capture(roots[0])
    val elsewhere = File(scratch, "elsewhere.iq").apply { writeBytes(File(linked[0]).readBytes()) }
    val linkedSelected = selected(linked)
    File(linked[0]).delete()
    if (link(File(linked[0]), elsewhere)) {
        case("a link at the data file's name", linked, linkedSelected)
        val folderLink = File(roots[0], "20261220-101500Z-91")
        check(link(folderLink, File(good[0]).parentFile)) { "a folder link" }
        val throughLink = good.map { File(folderLink, File(it).name).path }.toTypedArray()
        case("a capture folder that is a link", throughLink, selected(good))
    } else {
        println("SKIP: symbolic links cannot be made here; the link cases did not run")
    }
    for ((what, request) in cases) {
        val before = app.started.size
        check(!CaptureShare.offer(app, request.first, request.second, "I/Q capture") && app.started.size == before) {
            "$what is not shared"
        }
    }
    check(CaptureShare.offer(app, good, selected(good), "I/Q capture")) { "the pair itself still is" }
}

private fun aShareThatCannotStartAnswersFalse() {
    val app = App(sharedFiles)
    val paths = capture(CaptureShare.roots(app).map(::File)[0])
    FileProvider.refuses = true
    try {
        check(!CaptureShare.offer(app, paths, selected(paths), "I/Q capture")) { "a provider that refuses the path" }
    } finally {
        FileProvider.refuses = false
    }
    val nobody = object : Context() {
        override val filesDir = app.filesDir
        override val cacheDir = app.cacheDir

        override fun getExternalFilesDir(type: String?): File = sharedFiles

        override fun startActivity(intent: Intent) = throw IllegalStateException("No Activity found to handle Intent")
    }
    check(!CaptureShare.offer(nobody, paths, selected(paths), "I/Q capture")) { "a chooser that cannot start" }
}

/** A symbolic link at [at] to [target]; false where this host cannot make one. */
private fun link(at: File, target: File): Boolean = try {
    Files.createSymbolicLink(at.toPath(), target.toPath())
    true
} catch (_: UnsupportedOperationException) {
    false
} catch (_: java.io.IOException) {
    false
} catch (_: SecurityException) {
    false
}

fun main() {
    try {
        rootsAreBesideTheRecordingRoots()
        aShareOffersBothFilesReadOnlyWithoutACopy()
        anythingButTheSelectedPairIsRefused()
        aShareThatCannotStartAnswersFalse()
    } finally {
        Files.walk(scratch.toPath()).use { paths -> paths.sorted(Comparator.reverseOrder()).forEach(Files::delete) }
    }
    println("PASS: an I/Q capture is shared as its two files, read-only, without a copy, and nothing else is")
}
