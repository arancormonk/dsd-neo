// SPDX-License-Identifier: GPL-3.0-or-later
package io.github.arancormonk.dsdneo

import android.content.ContentResolver
import android.net.Uri
import android.os.CancellationSignal
import android.os.ParcelFileDescriptor
import android.system.ErrnoException
import android.system.Os
import android.system.StructStat
import android.system.StructTimespec
import java.io.File
import java.io.FileNotFoundException
import java.io.RandomAccessFile
import java.nio.file.Files
import java.nio.file.StandardCopyOption
import java.nio.file.attribute.FileTime
import java.util.Collections
import java.util.concurrent.ConcurrentHashMap
import java.util.zip.ZipFile

// #940: an I/Q capture's Save, RecordingExport under the capture pair policy. Both files go into one ZIP under their
// own names; one gone, replaced, short or grown at any step fails the whole save and keeps nothing; a cancel during
// the sync keeps nothing; and the ZIP stops before it would need Zip64, at the exact boundary (a lowered limit stands
// in for 4 GiB).

/** Plays a document provider: each document is a real file. */
private class Provider : ContentResolver() {
    val documents = ConcurrentHashMap<String, File>()
    val calls: MutableList<String> = Collections.synchronizedList(mutableListOf())
    val deleted: MutableList<String> = Collections.synchronizedList(mutableListOf())
    val descriptors = ConcurrentHashMap<String, ParcelFileDescriptor>()

    // A provider that will not delete a document (the platform's answers false).
    @Volatile
    var refusesDelete = false

    // A provider that opens an existing document without cutting it (one that ignores the t of "wt").
    @Volatile
    var keepsOld = false

    // A provider whose document takes no write: the first write to it throws.
    @Volatile
    var refusesWrites = false

    override fun openFileDescriptor(uri: Uri, mode: String, cancellationSignal: CancellationSignal?): ParcelFileDescriptor? {
        calls += "open $mode $uri"
        cancellationSignal?.throwIfCanceled()
        val file = documents[uri.toString()] ?: throw FileNotFoundException("no document $uri")
        val opened = if (refusesWrites) ParcelFileDescriptor(file, "r") else ParcelFileDescriptor(file, mode, mode == "wt" && !keepsOld, false)
        return opened.also { descriptors[uri.toString()] = it }
    }

    override fun deleteDocument(uri: Uri): Boolean {
        calls += "delete $uri"
        if (refusesDelete) return false
        deleted += uri.toString()
        return true
    }
}

private val scratch: File = Files.createTempDirectory("dsd-capture-export").toFile()
private var serial = 0
private var nextId = 0L

private fun Provider.add(old: ByteArray = ByteArray(0)): String {
    val name = "capture${++serial}"
    val uri = "content://com.example.documents/document/$name.zip"
    documents[uri] = File(scratch, "$name.provider").apply { writeBytes(old) }
    return uri
}

private fun bytes(size: Int, seed: Int) = ByteArray(size) { (it * 13 + seed).toByte() }

/** A capture as the store lists it: its folder, data file and sidecar, each file bigger than a chunk. */
private class Capture(dataBytes: Int = 3 * DocumentTransfer.CHUNK_BYTES + 7, sidecarBytes: Int = 2 * DocumentTransfer.CHUNK_BYTES + 3) {
    val folder = File(scratch, "20261220-101500Z-${++serial}").apply { mkdirs() }
    val data = File(folder, "dsdneo_20261220_101500Z.iq").apply { writeBytes(bytes(dataBytes, 1)) }
    val sidecar = File(folder, "dsdneo_20261220_101500Z.iq.json").apply { writeBytes(bytes(sidecarBytes, 2)) }
    val paths = arrayOf(data.path, sidecar.path)
    val names = arrayOf(data.name, sidecar.name)
    val selected = selected(paths)
}

/** [paths] as the capture store selects them: size, modification time (seconds, nanoseconds), device and inode. */
private fun selected(paths: Array<String>): LongArray = paths.flatMap { path ->
    try {
        val stat = Os.lstat(path)
        listOf(stat.st_size, stat.st_mtim.tv_sec, stat.st_mtim.tv_nsec, stat.st_dev, stat.st_ino)
    } catch (_: ErrnoException) {
        listOf(0L, 0L, 0L, 0L, 0L)
    }
}.toLongArray()

private fun save(provider: ContentResolver, capture: Capture, uri: String, id: Long = ++nextId, names: Array<String> = capture.names, policy: Int = RecordingExport.POLICY_CAPTURE_PAIR) =
    RecordingExport.transfer(provider, id, capture.paths, names, capture.selected, uri, true, policy)

private fun result(answer: Array<String>) = answer[0].toInt()

/** [file] replaced by another file with the same bytes and the same modification time: only its inode tells. */
private fun replaceInPlace(file: File) {
    val time = Files.getLastModifiedTime(file.toPath())
    val other = File(file.parentFile, "${file.name}.new")
    other.writeBytes(file.readBytes())
    Files.setLastModifiedTime(other.toPath(), time)
    Files.move(other.toPath(), file.toPath(), StandardCopyOption.REPLACE_EXISTING, StandardCopyOption.ATOMIC_MOVE)
    check(Files.getLastModifiedTime(file.toPath()) == time) { "the replacement keeps the time" }
}

/** Run [body] with a hook told of every read of a pair's file; the hook is taken away afterwards. */
private fun <T> whileReading(hook: (String, Long) -> Unit, body: () -> T): T {
    RecordingExport.pairRead = hook
    try {
        return body()
    } finally {
        RecordingExport.pairRead = { _, _ -> }
    }
}

private fun checkNothingKept(provider: Provider, uri: String, what: String) {
    check(uri in provider.deleted) { "$what: the document is deleted" }
    check(provider.descriptors.getValue(uri).closedWithError != null) { "$what: the provider is told the write failed" }
}

private fun aPairIsOneZipOfBothFilesUnderTheirNames() {
    val provider = Provider()
    val capture = Capture()
    val uri = provider.add()
    val synced = Os.synced.size
    val answer = save(provider, capture, uri)
    check(answer.toList() == listOf(RecordingExport.DONE.toString())) { "a pair is saved: ${answer.toList()}" }
    ZipFile(provider.documents.getValue(uri)).use { zip ->
        val entries = zip.entries().toList()
        check(entries.map { it.name } == capture.names.toList()) { "exactly the two entries, data first: ${entries.map { it.name }}" }
        for ((index, entry) in entries.withIndex()) {
            val content = zip.getInputStream(entry).use { it.readBytes() }
            check(content.contentEquals(File(capture.paths[index]).readBytes())) { "entry $index holds its file" }
        }
    }
    check(Os.synced.size == synced + 1 && provider.deleted.isEmpty()) { "synced and kept" }
}

private fun anythingButTheExactPairIsRefused() {
    val provider = Provider()
    val capture = Capture(100, 10)
    val cases = listOf(
        "other names" to { uri: String -> save(provider, capture, uri, names = arrayOf("a.iq", "a.iq.json")) },
        "the names swapped" to { uri: String -> save(provider, capture, uri, names = capture.names.reversedArray()) },
        "one file" to { uri: String ->
            RecordingExport.transfer(provider, ++nextId, arrayOf(capture.paths[0]), arrayOf(capture.names[0]), capture.selected.copyOf(5), uri, true, RecordingExport.POLICY_CAPTURE_PAIR)
        },
        "no inspected devices and inodes" to { uri: String ->
            val bare = capture.paths.indices.flatMap { i -> (0 until 3).map { capture.selected[i * 5 + it] } }.toLongArray()
            RecordingExport.transfer(provider, ++nextId, capture.paths, capture.names, bare, uri, true, RecordingExport.POLICY_CAPTURE_PAIR)
        },
        "not a ZIP" to { uri: String ->
            RecordingExport.transfer(provider, ++nextId, capture.paths, capture.names, capture.selected, uri, false, RecordingExport.POLICY_CAPTURE_PAIR)
        },
        "an unknown policy" to { uri: String -> save(provider, capture, uri, policy = 9) },
    )
    for ((what, run) in cases) {
        val uri = provider.add()
        check(result(run(uri)) == RecordingExport.FAILED) { "$what fails" }
        check(provider.calls.none { it.endsWith(uri) }) { "$what: the document is never opened" }
    }
}

/**
 * The sidecar's name gone while the data file is copied: the whole save is missing, and names it. The stub's lstat()
 * says the name is gone: the sidecar itself stays, open, as Windows would keep it.
 */
private fun aSecondEntryGoneFailsTheWholeSave() {
    val provider = Provider()
    val capture = Capture()
    val uri = provider.add()
    var gone = false
    var answered = 0
    Os.lstatAnswer = { path, stat ->
        if (gone && path == capture.sidecar.path) {
            answered++
            throw ErrnoException("lstat", android.system.OsConstants.ENOENT)
        }
        stat
    }
    val answer = try {
        whileReading({ path, _ -> if (path == capture.data.path) gone = true }) { save(provider, capture, uri) }
    } finally {
        Os.lstatAnswer = { _, stat -> stat }
    }
    check(gone && answered > 0) { "the sidecar's name went while the data file was read" }
    check(answer.toList() == listOf(RecordingExport.MISSING.toString(), capture.sidecar.path)) { "missing, naming it: ${answer.toList()}" }
    checkNothingKept(provider, uri, "a sidecar gone")
}

/** The data file replaced (same bytes, same time) while the sidecar is copied: only the inode tells, and it does. */
private fun aFirstEntryReplacedDuringTheSecondFailsTheWholeSave() {
    val provider = Provider()
    val capture = Capture()
    val uri = provider.add()
    var replaced = false
    val answer = whileReading({ path, _ ->
        if (path == capture.sidecar.path && !replaced) {
            replaced = true
            replaceInPlace(capture.data)
        }
    }) { save(provider, capture, uri) }
    check(replaced) { "the data file was replaced mid-save" }
    check(answer.toList() == listOf(RecordingExport.CHANGED.toString(), capture.data.path)) { "changed, naming it: ${answer.toList()}" }
    checkNothingKept(provider, uri, "a first entry replaced")
}

/** A file cut short or grown while it is read: the bytes read are not its size, and the whole save is changed. */
private fun aShortOrLongerEntryFailsTheWholeSave() {
    for ((what, change) in listOf<Pair<String, (File) -> Unit>>(
        "a short read" to { file -> RandomAccessFile(file, "rw").use { it.setLength(it.length() / 2) } },
        "a longer file" to { file -> file.appendBytes(bytes(5000, 9)) },
    )) {
        val provider = Provider()
        val capture = Capture()
        val uri = provider.add()
        var changed = false
        val answer = whileReading({ path, read ->
            if (path == capture.data.path && read > 0 && !changed) {
                changed = true
                change(capture.data)
            }
        }) { save(provider, capture, uri) }
        check(answer.toList() == listOf(RecordingExport.CHANGED.toString(), capture.data.path)) { "$what is changed: ${answer.toList()}" }
        checkNothingKept(provider, uri, what)
    }
}

/**
 * One baseline, taken before either entry is read: the sidecar replaced (same bytes, same time) while the data file is
 * copied is a new inode under its name, so the save is changed, and what was read is the file selected.
 */
private fun aSecondEntryReplacedDuringTheFirstFailsTheWholeSave() {
    val provider = Provider()
    val capture = Capture()
    val uri = provider.add()
    // The sidecar is held open from the start, so its replacement is stood in by the stub: its name now leads to
    // another inode, the same size and time.
    var replaced = false
    var answered = 0
    Os.lstatAnswer = { path, stat ->
        if (replaced && path == capture.sidecar.path) {
            answered++
            StructStat(stat.st_mode, stat.st_size, stat.st_mtim, stat.st_dev, stat.st_ino + 1)
        } else {
            stat
        }
    }
    val answer = try {
        whileReading({ path, _ -> if (path == capture.data.path) replaced = true }) { save(provider, capture, uri) }
    } finally {
        Os.lstatAnswer = { _, stat -> stat }
    }
    check(replaced && answered > 0) { "the sidecar was replaced while the data file was read" }
    check(answer.toList() == listOf(RecordingExport.CHANGED.toString(), capture.sidecar.path)) {
        "changed, naming the sidecar: ${answer.toList()}"
    }
    checkNothingKept(provider, uri, "a second entry replaced during the first")
}

/** A read that ends early on a file whose identity never changes: the bytes read are not its size. */
private fun anEarlyEndOfAnUnchangedFileFailsTheWholeSave() {
    val provider = Provider()
    val capture = Capture()
    val uri = provider.add()
    RecordingExport.pairStream = { path, input ->
        if (path != capture.data.path) {
            input
        } else {
            object : java.io.FilterInputStream(input) {
                private var given = 0

                override fun read(b: ByteArray, off: Int, len: Int): Int {
                    if (given >= DocumentTransfer.CHUNK_BYTES) return -1
                    val n = super.read(b, off, minOf(len, DocumentTransfer.CHUNK_BYTES - given))
                    if (n > 0) given += n
                    return n
                }
            }
        }
    }
    val answer = try {
        save(provider, capture, uri)
    } finally {
        RecordingExport.pairStream = { _, input -> input }
    }
    check(answer.toList() == listOf(RecordingExport.CHANGED.toString(), capture.data.path)) {
        "an early end is changed, naming the file: ${answer.toList()}"
    }
    checkNothingKept(provider, uri, "an early end")
}

/** A cancel during the last pair check before the document is closed keeps nothing. */
private fun aCancelDuringTheFinalCheckKeepsNothing() {
    val provider = Provider()
    val capture = Capture()
    val uri = provider.add()
    val id = ++nextId
    var synced = false
    var cancelledInCheck = false
    Os.fsyncHook = { synced = true }
    Os.lstatHook = { path ->
        if (synced && path == capture.sidecar.path && !cancelledInCheck) {
            cancelledInCheck = true
            RecordingExport.cancel(id)
        }
    }
    val answer = try {
        save(provider, capture, uri, id = id)
    } finally {
        Os.fsyncHook = {}
        Os.lstatHook = {}
    }
    check(cancelledInCheck) { "the cancel came during the check after the sync" }
    check(result(answer) == RecordingExport.CANCELLED) { "a cancel during the final check cancels: ${answer.toList()}" }
    checkNothingKept(provider, uri, "a cancel during the final check")
}

/** A pair already changed when the save starts leaves the document the user picked untouched. */
private fun aPairChangedBeforeTheStartLeavesTheDocumentAlone() {
    val provider = Provider()
    val capture = Capture()
    capture.sidecar.appendBytes(byteArrayOf(1))
    val uri = provider.add()
    val answer = save(provider, capture, uri)
    check(answer.toList() == listOf(RecordingExport.CHANGED.toString(), capture.sidecar.path)) { "changed: ${answer.toList()}" }
    check(provider.calls.none { it.endsWith(uri) }) { "the document is never opened" }
}

/** A descriptor whose fstat() changes after the start (name and byte count unchanged): changed, and nothing kept. */
private fun aDescriptorChangedAfterTheStartFailsTheWholeSave() {
    val provider = Provider()
    val capture = Capture()
    val uri = provider.add()
    var reading = false
    var answered = 0
    Os.fstatAnswer = { _, stat ->
        if (reading) {
            answered++
            StructStat(stat.st_mode, stat.st_size, StructTimespec(stat.st_mtim.tv_sec + 1, stat.st_mtim.tv_nsec), stat.st_dev, stat.st_ino)
        } else {
            stat
        }
    }
    val answer = try {
        whileReading({ path, _ -> if (path == capture.data.path) reading = true }) { save(provider, capture, uri) }
    } finally {
        Os.fstatAnswer = { _, stat -> stat }
    }
    check(answered > 0) { "the descriptor was asked again after the start" }
    check(answer.toList() == listOf(RecordingExport.CHANGED.toString(), capture.data.path)) {
        "a descriptor that changed is changed: ${answer.toList()}"
    }
    checkNothingKept(provider, uri, "a descriptor changed after the start")
}

/**
 * A file that grows while it is read stops at the first byte past its selected size, before that chunk reaches the
 * ZIP: changed, never too large, though the growth would take the ZIP past its limit.
 */
private fun aGrowingEntryStopsAtItsSize() {
    val provider = Provider()
    val capture = Capture()
    val measured = provider.add()
    check(result(save(provider, capture, measured)) == RecordingExport.DONE) { "measured" }
    val length = provider.documents.getValue(measured).length()
    val growing = Capture()
    val uri = provider.add()
    var grown = false
    RecordingExport.pairZipLimit = length + 1000
    val answer = try {
        whileReading({ path, _ ->
            if (path == growing.data.path && !grown) {
                grown = true
                growing.data.appendBytes(bytes(4 * DocumentTransfer.CHUNK_BYTES, 3))
            }
        }) { save(provider, growing, uri) }
    } finally {
        RecordingExport.pairZipLimit = RecordingExport.ZIP64_BYTES
    }
    check(grown) { "the data file grew while it was read" }
    check(answer.toList() == listOf(RecordingExport.CHANGED.toString(), growing.data.path)) {
        "a file read past its size is changed, not too large: ${answer.toList()}"
    }
    checkNothingKept(provider, uri, "a growing entry")
}

/** Another file in the sidecar's place since the capture store inspected it, the same size and time: refused at once. */
private fun aFileReplacedSinceItsInspectionIsRefused() {
    val provider = Provider()
    val capture = Capture()
    replaceInPlace(capture.sidecar) // not open yet: the files are opened when the save starts
    val uri = provider.add()
    val answer = save(provider, capture, uri)
    check(answer.toList() == listOf(RecordingExport.CHANGED.toString(), capture.sidecar.path)) {
        "a file replaced since its inspection is changed: ${answer.toList()}"
    }
    check(provider.calls.none { it.endsWith(uri) }) { "and the document is never opened" }
}

/**
 * The sidecar written to in place while the data file is copied, its time put back once its first bytes are read: the
 * check right before its entry still sees the change. (Put back before that check, it would not be seen: a documented
 * limit, as no content is hashed.)
 */
private fun aRewriteBeforeTheEntryIsCaught() {
    val provider = Provider()
    val capture = Capture()
    val uri = provider.add()
    val time = Files.getLastModifiedTime(capture.sidecar.toPath())
    var rewritten = false
    var restored = false
    val answer = whileReading({ path, _ ->
        if (path == capture.data.path && !rewritten) {
            rewritten = true
            RandomAccessFile(capture.sidecar, "rw").use { it.write(bytes(64, 77)) }
            Files.setLastModifiedTime(capture.sidecar.toPath(), FileTime.fromMillis(time.toMillis() + 5_000))
        } else if (path == capture.sidecar.path && !restored) {
            restored = true
            Files.setLastModifiedTime(capture.sidecar.toPath(), time)
        }
    }) { save(provider, capture, uri) }
    check(rewritten && !restored) { "rewritten during the data file's copy, and caught before the sidecar was read" }
    check(answer.toList() == listOf(RecordingExport.CHANGED.toString(), capture.sidecar.path)) {
        "a file written to before its entry is changed: ${answer.toList()}"
    }
    checkNothingKept(provider, uri, "a rewrite before the entry")
}

/**
 * A save that fails after its document was written, into a provider that will not delete it: the save says the file
 * picked may be incomplete, never that nothing was kept.
 */
private fun aFailedSaveThatCannotBeRemovedSaysSo() {
    val provider = Provider().apply { refusesDelete = true }
    val capture = Capture()
    val uri = provider.add()
    var synced = false
    Os.fsyncHook = { synced = true }
    Os.lstatAnswer = { path, stat ->
        if (synced && path == capture.sidecar.path) {
            StructStat(stat.st_mode, stat.st_size, stat.st_mtim, stat.st_dev, stat.st_ino + 1)
        } else {
            stat
        }
    }
    val answer = try {
        save(provider, capture, uri)
    } finally {
        Os.fsyncHook = {}
        Os.lstatAnswer = { _, stat -> stat }
    }
    check(synced) { "the document was synced before the change was found" }
    check(result(answer) == RecordingExport.INCOMPLETE) { "a document the provider kept is incomplete: ${answer.toList()}" }
    check(uri !in provider.deleted && provider.calls.contains("delete $uri")) { "its delete was asked and refused" }
    check(provider.descriptors.getValue(uri).closedWithError != null) { "the provider is told the write failed" }
}

/** A capture save whose data file is found replaced at its first entry, before any byte reached the document. */
private fun failBeforeTheFirstByte(provider: Provider, capture: Capture, uri: String): Array<String> {
    var checking = false
    Os.lstatHook = { path -> if (path == capture.data.path) checking = true }
    Os.lstatAnswer = { path, stat ->
        if (checking && path == capture.data.path) {
            StructStat(stat.st_mode, stat.st_size, stat.st_mtim, stat.st_dev, stat.st_ino + 1)
        } else {
            stat
        }
    }
    try {
        return save(provider, capture, uri)
    } finally {
        Os.lstatHook = {}
        Os.lstatAnswer = { _, stat -> stat }
    }
}

/**
 * A capture save that fails once its document is open, before any byte reached it, counts the document as written:
 * the "wt" open may have cut it. It is deleted, or the save says the file picked may be incomplete or gone. A call
 * recording export that fails is deleted as before.
 */
private fun aFailureAfterTheOpenCountsTheDocumentAsWritten() {
    for (refuses in listOf(false, true)) {
        val provider = Provider().apply { refusesDelete = refuses }
        val capture = Capture()
        val uri = provider.add(bytes(500, 42))
        val answer = failBeforeTheFirstByte(provider, capture, uri)
        val expected = if (refuses) RecordingExport.INCOMPLETE else RecordingExport.CHANGED
        check(result(answer) == expected) { "a failure after the open, refuses=$refuses: ${answer.toList()}" }
        check(provider.calls.contains("delete $uri")) { "its delete is asked, refuses=$refuses" }
    }

    // A call recording export whose selection went stale once the document was open: deleted, as on main.
    val provider = Provider().apply { keepsOld = true }
    val capture = Capture()
    val recordingsUri = provider.add(bytes(500, 42))
    var asked = 0
    RecordingExport.selectionCurrent = { ++asked < 2 }
    try {
        val exported = save(provider, capture, recordingsUri, names = arrayOf("S/a.iq", "S/b.json"), policy = RecordingExport.POLICY_RECORDINGS)
        check(result(exported) == RecordingExport.CHANGED) { "a stale export is changed: ${exported.toList()}" }
    } finally {
        RecordingExport.selectionCurrent = { true }
    }
    check(recordingsUri in provider.deleted) { "a recording export's failed document is deleted" }
}

/**
 * A file gone wins over one changed, whichever is looked at first: at the start (the document is never opened) and
 * at the check before the document is kept.
 */
private fun aGoneFileWinsOverAChangedOne() {
    val provider = Provider()
    val capture = Capture()
    capture.data.appendBytes(byteArrayOf(1))
    check(capture.sidecar.delete()) { "the sidecar is removed" }
    val uri = provider.add()
    val answer = save(provider, capture, uri)
    check(answer.toList() == listOf(RecordingExport.MISSING.toString(), capture.sidecar.path)) { "at the start: ${answer.toList()}" }
    check(provider.calls.none { it.endsWith(uri) }) { "the document is never opened" }

    val late = Capture()
    val kept = provider.add()
    Os.fsyncHook = {
        Files.setLastModifiedTime(late.data.toPath(), FileTime.fromMillis(late.data.lastModified() + 5_000))
        late.sidecar.delete()
    }
    val after = try {
        save(provider, late, kept)
    } finally {
        Os.fsyncHook = {}
    }
    check(after.toList() == listOf(RecordingExport.MISSING.toString(), late.sidecar.path)) { "before the document is kept: ${after.toList()}" }
    checkNothingKept(provider, kept, "a file gone before the document is kept")
}

/** A first write to the document that throws counts as written: the document is deleted, or the save says it is left. */
private fun aFirstWriteThatFailsCountsAsWritten() {
    for (refuses in listOf(false, true)) {
        val provider = Provider().apply { refusesDelete = refuses; refusesWrites = true }
        val capture = Capture()
        val uri = provider.add(bytes(500, 42))
        val answer = save(provider, capture, uri)
        val expected = if (refuses) RecordingExport.INCOMPLETE else RecordingExport.FAILED
        check(result(answer) == expected) { "a failed first write, refuses=$refuses: ${answer.toList()}" }
        check(provider.calls.contains("delete $uri")) { "its delete is asked, refuses=$refuses" }
    }
}

/** While the document syncs: a cancel, or a file replaced, keeps nothing. */
private fun aCancelOrAChangeDuringTheSyncKeepsNothing() {
    val provider = Provider()
    val capture = Capture()
    val uri = provider.add()
    val id = ++nextId
    Os.fsyncHook = { RecordingExport.cancel(id) }
    val cancelled = try {
        save(provider, capture, uri, id = id)
    } finally {
        Os.fsyncHook = {}
    }
    check(result(cancelled) == RecordingExport.CANCELLED) { "a cancel during the sync cancels: ${cancelled.toList()}" }
    checkNothingKept(provider, uri, "a cancel during the sync")

    val replacedUri = provider.add()
    Os.fsyncHook = { replaceInPlace(capture.sidecar) }
    val replaced = try {
        save(provider, capture, replacedUri)
    } finally {
        Os.fsyncHook = {}
    }
    check(replaced.toList() == listOf(RecordingExport.CHANGED.toString(), capture.sidecar.path)) {
        "a file replaced during the sync is changed: ${replaced.toList()}"
    }
    checkNothingKept(provider, replacedUri, "a file replaced during the sync")
}

/** The ZIP may be one byte below the limit, never at it: the exact boundary, with the limit lowered from 4 GiB. */
private fun theZipStopsBeforeItWouldNeedZip64() {
    val provider = Provider()
    val capture = Capture()
    val measured = provider.add()
    check(result(save(provider, capture, measured)) == RecordingExport.DONE) { "measured" }
    val length = provider.documents.getValue(measured).length()
    try {
        RecordingExport.pairZipLimit = length
        val at = provider.add()
        check(result(save(provider, capture, at)) == RecordingExport.TOO_LARGE) { "a ZIP that would reach the limit is too large" }
        checkNothingKept(provider, at, "a ZIP at the limit")
        RecordingExport.pairZipLimit = length + 1
        val below = provider.add()
        check(result(save(provider, capture, below)) == RecordingExport.DONE) { "one byte below the limit is saved" }
        check(provider.documents.getValue(below).length() == length) { "the same ZIP" }
    } finally {
        RecordingExport.pairZipLimit = RecordingExport.ZIP64_BYTES
    }
    check(RecordingExport.ZIP64_BYTES == 0xFFFFFFFFL) { "the limit is the first size ZipOutputStream writes Zip64 for" }
    // A call recording export knows no such limit (it writes Zip64 when it must): the policy alone sets it.
    RecordingExport.pairZipLimit = 1
    try {
        val recordings = provider.add()
        check(result(save(provider, capture, recordings, names = arrayOf("S/a.iq", "S/b.json"), policy = RecordingExport.POLICY_RECORDINGS)) == RecordingExport.DONE) {
            "a call recording export is not held to the pair's limit"
        }
    } finally {
        RecordingExport.pairZipLimit = RecordingExport.ZIP64_BYTES
    }
}

/** One transfer's cancel never reaches the next, a capture's or a recording's. */
private fun aCancelledTransferLeavesTheNextCaptureSaveAlone() {
    val provider = Provider()
    val capture = Capture(1000, 100)
    val early = ++nextId
    RecordingExport.cancel(early)
    val earlyUri = provider.add()
    check(result(save(provider, capture, earlyUri, id = early)) == RecordingExport.CANCELLED) { "cancelled before it began" }
    check(provider.calls.none { it.endsWith(earlyUri) }) { "and never opened" }
    check(result(save(provider, capture, provider.add())) == RecordingExport.DONE) { "the next save runs as usual" }
}

private fun withScratchRemoved(root: File, body: () -> Unit) {
    try {
        body()
    } catch (e: Throwable) {
        runCatching { removeTree(root) }.exceptionOrNull()?.let(e::addSuppressed)
        throw e
    }
    removeTree(root)
}

private fun removeTree(root: File) {
    Files.walk(root.toPath()).use { paths -> paths.sorted(Comparator.reverseOrder()).forEach(Files::delete) }
}

fun main() {
    withScratchRemoved(scratch) {
        aPairIsOneZipOfBothFilesUnderTheirNames()
        anythingButTheExactPairIsRefused()
        aSecondEntryGoneFailsTheWholeSave()
        aFirstEntryReplacedDuringTheSecondFailsTheWholeSave()
        aShortOrLongerEntryFailsTheWholeSave()
        aCancelOrAChangeDuringTheSyncKeepsNothing()
        aSecondEntryReplacedDuringTheFirstFailsTheWholeSave()
        anEarlyEndOfAnUnchangedFileFailsTheWholeSave()
        aCancelDuringTheFinalCheckKeepsNothing()
        aPairChangedBeforeTheStartLeavesTheDocumentAlone()
        aDescriptorChangedAfterTheStartFailsTheWholeSave()
        aGrowingEntryStopsAtItsSize()
        aFileReplacedSinceItsInspectionIsRefused()
        aRewriteBeforeTheEntryIsCaught()
        aFailedSaveThatCannotBeRemovedSaysSo()
        aFailureAfterTheOpenCountsTheDocumentAsWritten()
        aGoneFileWinsOverAChangedOne()
        aFirstWriteThatFailsCountsAsWritten()
        theZipStopsBeforeItWouldNeedZip64()
        aCancelledTransferLeavesTheNextCaptureSaveAlone()
        check(ParcelFileDescriptor.openCount() == 0) { "every descriptor is closed: ${ParcelFileDescriptor.openCount()} open" }
        check(Os.openCount() == 0) { "every capture file opened is closed: ${Os.openCount()} open" }
    }
    println("PASS: an I/Q capture's Save is one ZIP of its exact pair, fails whole at any change, and never needs Zip64")
}
