// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

package io.github.arancormonk.dsdneo

import android.content.ContentResolver
import android.os.CancellationSignal
import android.os.OperationCanceledException
import android.util.Log
import java.io.File
import java.io.FileDescriptor
import java.io.FileInputStream
import java.io.FileNotFoundException
import java.io.FilterInputStream
import java.io.FilterOutputStream
import java.io.IOException
import java.io.InputStream
import java.io.OutputStream
import java.util.zip.Deflater
import java.util.zip.ZipEntry
import java.util.zip.ZipOutputStream

/**
 * Call recording export and save (#708, D9): the Android half that DecoderHostAndroid calls over JNI.
 *
 * [transfer] runs on the host's transfer worker thread, never on a main thread, and writes straight into the document
 * the user picked through [DocumentCopies.beginWrite]: no temp copy, and the same truncation, sync, pipe-safe failure
 * and delete as the backup's save. An export is one ZIP; a save copies one recording as it is.
 *
 * Each transfer has its own CancellationSignal: [cancel] stops that transfer only (the user's Cancel), at its next
 * chunk or in the provider call it waits in, and the next transfer runs as usual. DocumentCopies.abort(), at
 * teardown, cancels it too and refuses every later one.
 *
 * An I/Q capture's Save (#940) is a ZIP of its two files under [POLICY_CAPTURE_PAIR] ([CapturePair]): neither may be
 * left out, both are checked before and after each is copied and together again before the document is kept and
 * before a Download-folder row is published, and the ZIP stops before it would need Zip64 ([TOO_LARGE]).
 */
object RecordingExport {
    private const val TAG = "dsd-neo"

    /** [transfer] results. Must match DecoderHost::RecordingTransferResult. */
    const val DONE = 0
    const val FAILED = 1
    const val CANCELLED = 2
    const val MISSING = 3

    /** A recording is not the file selected any more: the transfer keeps nothing, and the user exports again. */
    const val CHANGED = 6

    /** A capture pair's ZIP would reach [ZIP64_BYTES]: nothing is kept. */
    const val TOO_LARGE = 7

    /**
     * A capture pair's save failed after the document was written to, and the provider did not confirm its removal: a
     * partial (or emptied) file may be left where the user picked.
     */
    const val INCOMPLETE = 8

    /** [transfer] policies. Must match DecoderHost::RecordingTransferPolicy. */
    const val POLICY_RECORDINGS = 0
    const val POLICY_CAPTURE_PAIR = 1

    /** The first ZIP size ZipOutputStream writes Zip64 records for. Must match kCaptureZipLimitBytes, capture_zip.h. */
    const val ZIP64_BYTES = 0xFFFFFFFFL

    /** Thrown by [openSelected] at a recording that is not the file selected: the whole transfer is abandoned. */
    internal class RecordingChangedException(val path: String) : IOException("not the recording selected: $path")

    /** The store read storage again since the selection ([selectionCurrent]): the whole transfer is abandoned. */
    private class SelectionStaleException : IOException("the recordings were read again since they were selected")

    /** A recording as the store selected it: its size and modification time. */
    internal data class Selected(
        val size: Long,
        val seconds: Long,
        val nanos: Long,
        /** An I/Q capture's file: the device and inode the capture store inspected (null for a call recording). */
        val device: Long? = null,
        val inode: Long? = null,
    )

    /**
     * Entries are DEFLATED at level 0: stored blocks that still stream with data descriptors (STORED would need each
     * entry's CRC and size before its bytes). Measured on the fixture recordings (#708), BEST_SPEED shrinks 8 kHz
     * digital voice by 13% and 48 kHz NFM by 23% at about sixty times the CPU time. It pays only for a document that
     * takes bytes slower than about 13% of the deflate rate: about 9 MB/s at the measuring desktop's 66 MB/s, less on
     * a phone, while documents are written to local storage far faster.
     */
    private const val LEVEL = Deflater.NO_COMPRESSION

    /**
     * How a transfer opens each recording: [openSelected]. A test swaps it to feed a FIFO, which the check refuses, to
     * hold an export between chunks.
     */
    @Volatile
    internal var inputOpener: (String, Selected) -> InputStream? = ::openSelected

    /**
     * Whether transfer [id]'s selection still stands: the store has not started reading storage again since it was
     * selected (DecoderHostAndroid's token). Asked before the first recording is read and before the document is kept.
     * A test swaps it.
     */
    @Volatile
    internal var selectionCurrent: (Long) -> Boolean = { DsdNative.nativeRecordingSelectionCurrent(it) }

    /** The size a capture pair's ZIP must stay below; a test lowers it to reach the boundary with small files. */
    @Volatile
    internal var pairZipLimit: Long = ZIP64_BYTES

    /** Told of every read of a capture pair's file, with the bytes read from it so far; a test acts between chunks. */
    @Volatile
    internal var pairRead: (String, Long) -> Unit = { _, _ -> }

    /** What a capture pair's file is read through; a test wraps it to end a read early on an unchanged file. */
    @Volatile
    internal var pairStream: (String, InputStream) -> InputStream = { _, input -> input }

    /** A capture pair's ZIP reached [pairZipLimit]. */
    private class ZipTooLargeException : IOException("the ZIP would need Zip64")

    /** One transfer: its id (DecoderHostAndroid's, rising), signal and the source bytes it has copied. */
    private class Transfer(val id: Long, val signal: CancellationSignal) {
        @Volatile
        var bytes = 0L
    }

    private val lock = Any()
    private var current: Transfer? = null

    /** Every transfer up to this id was cancelled; one cancelled before it began never starts. */
    private var cancelledThrough = 0L

    /** Cancel transfer [id], running or still to begin. */
    @JvmStatic
    fun cancel(id: Long) {
        val signal = synchronized(lock) {
            cancelledThrough = maxOf(cancelledThrough, id)
            current?.takeIf { it.id == id }?.signal
        }
        signal?.cancel()
    }

    /** The source bytes transfer [id] has written so far, or -1 when it is not running. */
    @JvmStatic
    fun progress(id: Long): Long = synchronized(lock) { current?.takeIf { it.id == id } }?.bytes ?: -1L

    /**
     * Write [paths] into the document [uriText] names: one ZIP whose entries are named [names] when [zip], else the
     * one file as it is. [selected] holds three numbers per path, its size and its modification time's seconds and
     * nanoseconds as the store selected it: right before each file is read it must still be that regular file, never
     * a link; one gone is left out, and any other difference abandons the whole transfer ([CHANGED]), writing nothing.
     *
     * A Download-folder row ([DownloadsSave]) is published once written, and deleted at every other exit. Its
     * publication still answers [cancel] until it begins; a row that could not be published fails the transfer, and so
     * does one a discard took before this transfer began (never written).
     *
     * Under [POLICY_CAPTURE_PAIR] [paths] are a capture's data file and sidecar, zipped under their own names: one gone
     * is [MISSING] and one changed or short is [CHANGED] for the whole transfer, which keeps nothing; a ZIP that would
     * reach [ZIP64_BYTES] is [TOO_LARGE].
     *
     * @return the result code, then the paths found gone (a ZIP leaves them out; all gone is [MISSING]) and, for
     * [CHANGED], the one found changed, as text: the store looks at each again. A selection that stopped standing
     * ([selectionCurrent]) is [CHANGED] with none named.
     */
    @JvmStatic
    fun transfer(
        resolver: ContentResolver,
        id: Long,
        paths: Array<String>,
        names: Array<String>,
        selected: LongArray,
        uriText: String,
        zip: Boolean,
        policy: Int = POLICY_RECORDINGS,
    ): Array<String> {
        if (!DownloadsSave.take(uriText)) {
            return arrayOf(FAILED.toString()) // a Download-folder row a discard already took
        }
        val missing = ArrayList<String>()
        val transfer = synchronized(lock) {
            if (id <= cancelledThrough) null else Transfer(id, CancellationSignal()).also { current = it }
        }
        if (transfer == null) {
            // Already cancelled: the row's delete is queued and nothing waits for it, since no Cancel can reach a
            // transfer that never became the current one.
            DownloadsSave.settle(resolver, uriText, false, CancellationSignal().apply { cancel() })
            return arrayOf(CANCELLED.toString())
        }
        val pair = pairOf(policy, paths, names, selected, zip)
        var result = FAILED
        try {
            try {
                if (policy == POLICY_RECORDINGS || pair != null) {
                    result = write(resolver, transfer, Request(paths, names, selected, uriText, zip, pair), missing)
                }
            } finally {
                // Still the current transfer, so a cancel reaches the publication.
                result = settled(resolver, transfer, uriText, result, pair, missing)
            }
        } finally {
            pair?.close()
            synchronized(lock) {
                if (current === transfer) current = null
            }
        }
        return arrayOf(result.toString(), *missing.toTypedArray())
    }

    /** What one [transfer] writes: its files as selected, where, how, and a capture's pair policy. */
    private class Request(
        val paths: Array<String>,
        val names: Array<String>,
        val selected: LongArray,
        val uriText: String,
        val zip: Boolean,
        val pair: CapturePair?,
    )

    /** [paths] as selected: three numbers each; null when [selected] does not hold three per path. */
    private fun selections(paths: Array<String>, selected: LongArray): List<Selected>? = when (selected.size) {
        paths.size * 3 -> paths.indices.map { Selected(selected[it * 3], selected[it * 3 + 1], selected[it * 3 + 2]) }
        // An I/Q capture pair's files: five numbers each, the device and inode inspected after the size and time.
        paths.size * 5 -> paths.indices.map {
            val at = it * 5
            Selected(selected[at], selected[at + 1], selected[at + 2], selected[at + 3], selected[at + 4])
        }
        else -> null
    }

    /**
     * The capture pair [paths] are under [POLICY_CAPTURE_PAIR]: a ZIP of exactly a data file and its sidecar, each
     * entry named as its file; null for any other policy or files.
     */
    private fun pairOf(policy: Int, paths: Array<String>, names: Array<String>, selected: LongArray, zip: Boolean) =
        if (policy != POLICY_CAPTURE_PAIR || !zip) {
            null
        } else {
            selections(paths, selected)?.takeIf { files -> files.all { it.inode != null } }
                ?.let { CapturePair(paths.toList(), it) }?.takeIf { it.named(names.toList()) }
        }

    /**
     * [result] once the document was settled: a written row that does not stand is cancelled or failed, or changed when
     * the selection stopped standing before its publication (asked on DownloadsSave's worker right before it); a
     * capture pair whose check there failed is missing or changed as that check found, its file named in [missing].
     */
    private fun settled(
        resolver: ContentResolver,
        transfer: Transfer,
        uriText: String,
        result: Int,
        pair: CapturePair?,
        missing: MutableList<String>,
    ): Int {
        // A capture pair's cancel is asked last, after its files' checks, right before the row is published.
        val current = {
            selectionCurrent(transfer.id) && (pair == null || (pair.stands() && !transfer.signal.isCanceled))
        }
        val stands = DownloadsSave.settle(resolver, uriText, result == DONE, transfer.signal, current)
        val broken = pair?.broken
        return when {
            result != DONE || stands -> result
            transfer.signal.isCanceled -> CANCELLED
            broken != null -> {
                missing += broken.path
                if (broken.gone) MISSING else CHANGED
            }
            !current() -> CHANGED
            else -> FAILED
        }
    }

    private fun write(
        resolver: ContentResolver,
        transfer: Transfer,
        request: Request,
        missing: MutableList<String>,
    ): Int {
        val selected = selectedFiles(request) ?: return FAILED
        // Before the document is opened for replacement: a transfer already known stale never truncates, or deletes, a
        // document the user picked. A pending Download-folder row made for it goes as for any other end (settled()).
        if (!selectionCurrent(transfer.id)) {
            Log.w(TAG, "call recordings were read again since they were selected; the document is left as it was")
            return CHANGED
        }
        // A capture's two files are opened, and their baseline taken, before the document is touched: a pair already
        // gone or changed leaves the document the user picked as it was.
        try {
            request.pair?.openBoth()
        } catch (e: CapturePair.Broken) {
            Log.w(TAG, "an I/Q capture file went or changed before it was saved; the document is left as it was", e)
            missing += e.path
            return if (e.gone) MISSING else CHANGED
        }
        val write = try {
            DocumentCopies.beginWrite(resolver, request.uriText, transfer.signal) ?: return FAILED
        } catch (e: Exception) {
            Log.w(TAG, "could not open the document for call recordings", e)
            return if (transfer.signal.isCanceled) CANCELLED else FAILED
        }
        return try {
            if (writeFiles(write, transfer, request, selected, missing)) {
                DONE
            } else {
                // Every recording went while the transfer ran: nothing to keep.
                abandon(write, request, FileNotFoundException("every recording is gone"), MISSING)
            }
        } catch (e: Exception) {
            abandon(write, request, e, failureOf(e, transfer, missing))
        } catch (e: Throwable) {
            // An Error still closes the document and leaves the transfers in flight, then goes on up.
            write.fail(e)
            throw e
        }
    }

    /** The files [request] writes, each as it was selected; null when it does not describe a ZIP or one file whole. */
    private fun selectedFiles(request: Request): Map<String, Selected>? {
        val paths = request.paths
        val described = if (request.zip) request.names.size == paths.size else paths.size == 1
        if (paths.isEmpty() || !described) {
            return null
        }
        return selections(paths, request.selected)?.let { paths.zip(it).toMap() }
    }

    /**
     * Writes [request]'s files into the open document [write] and closes it as good; false, with the document still
     * open, when every one of them was gone.
     */
    private fun writeFiles(
        write: DocumentCopies.DocumentWrite,
        transfer: Transfer,
        request: Request,
        selected: Map<String, Selected>,
        missing: MutableList<String>,
    ): Boolean {
        val pair = request.pair
        val steps = TransferSteps(transfer)
        val open: (String) -> InputStream? =
            if (pair != null) pair::open else { path -> inputOpener(path, selected.getValue(path)) }
        val counted = CountingOutputStream(write.output, if (pair != null) pairZipLimit else Long.MAX_VALUE)
        // Again once the provider's open (which may wait) is done, before the first recording is read.
        requireCurrent(transfer)
        val written = if (request.zip) {
            writeZip(counted, request.paths.toList(), request.names.toList(), steps, open, missing) {
                pair?.entryDone(it)
            }
        } else {
            writeOne(counted, request.paths[0], steps, open, missing)
        }
        if (written == 0) {
            return false
        }
        // Read again while it was written: the store may have given a path it named to another recording. Asked
        // again once the document is synced (that can wait), before it is closed as good; a capture's two files
        // are checked together each time.
        requireCurrent(transfer)
        pair?.verifyBoth()
        write.finish(counted.count) {
            requireCurrent(transfer)
            if (pair != null) {
                pair.verifyBoth()
                steps.check() // last before the close: a capture's Save cancelled until here keeps nothing
            }
        }
        return true
    }

    private fun requireCurrent(transfer: Transfer) {
        if (!selectionCurrent(transfer.id)) throw SelectionStaleException()
    }

    /** What a copy asks and tells [transfer] between chunks. */
    private class TransferSteps(private val transfer: Transfer) : DocumentTransfer.Steps {
        override fun check() {
            if (DocumentTransfer.isAborted) throw IOException("document transfers were aborted")
            transfer.signal.throwIfCanceled()
        }

        override fun copied(count: Int) {
            transfer.bytes += count
        }
    }

    /**
     * A failed write's result. The document counts as written once it is open ("wt" may have cut it): a capture
     * pair's document the provider would not delete is INCOMPLETE. A failure before the open leaves it as it was.
     */
    private fun abandon(write: DocumentCopies.DocumentWrite, request: Request, cause: Throwable, result: Int): Int =
        unlessLeft(write.fail(cause) || request.pair == null, result)

    /** The result code of a write that failed with [e], logged; a file it names goes in [missing]. */
    private fun failureOf(e: Exception, transfer: Transfer, missing: MutableList<String>): Int {
        when (e) {
            is CapturePair.Broken -> {
                Log.w(TAG, "an I/Q capture file went or changed while it was saved; nothing is kept", e)
                missing += e.path
                return if (e.gone) MISSING else CHANGED
            }
            is ZipTooLargeException -> {
                Log.w(TAG, "an I/Q capture is too large for one ZIP without Zip64; nothing is kept", e)
                return TOO_LARGE
            }
            is SelectionStaleException -> {
                Log.w(TAG, "call recordings were read again since they were selected; nothing is kept", e)
                return CHANGED
            }
            is RecordingChangedException -> {
                Log.w(TAG, "a call recording changed since it was selected; nothing is kept", e)
                missing += e.path // the store looks at it again, so the next export takes what is there now
                return CHANGED
            }
            else -> {
                Log.w(TAG, "could not write call recordings into a document", e)
                return if (transfer.signal.isCanceled) CANCELLED else FAILED
            }
        }
    }

    /** [result], or [INCOMPLETE] when a failed capture save's written document was not [discarded]: say what is true. */
    private fun unlessLeft(discarded: Boolean, result: Int): Int = if (discarded) result else INCOMPLETE

    /**
     * The recording at [path] opened once to read and checked to be the file [selected] names
     * ([RecordingDescriptor.open]): what is read is what was checked. Null when it is gone;
     * [RecordingChangedException] otherwise, a link and a name that cannot be read included.
     */
    internal fun openSelected(path: String, selected: Selected): InputStream? =
        when (val opened = RecordingDescriptor.open(path, selected.size, selected.seconds, selected.nanos)) {
            is RecordingDescriptor.Result.Opened -> DescriptorInputStream(opened.fd)
            RecordingDescriptor.Result.Gone -> null
            RecordingDescriptor.Result.Changed -> throw RecordingChangedException(path)
        }

    /** Reads [fd] and closes it with the stream: a FileInputStream made on a descriptor does not own it. */
    private class DescriptorInputStream(private val fd: FileDescriptor) : FilterInputStream(FileInputStream(fd)) {
        override fun close() {
            try {
                super.close()
            } finally {
                RecordingDescriptor.close(fd)
            }
        }
    }

    /**
     * Write [paths] into [output] as a ZIP, each entry named by [names] (a repeated name gains " (2)", " (3)", ...
     * before its extension), and finish the ZIP; [output] is flushed, never closed. A recording [open] finds gone is left
     * out and added to [missing].
     *
     * @return how many entries were written.
     */
    internal fun writeZip(
        output: OutputStream,
        paths: List<String>,
        names: List<String>,
        steps: DocumentTransfer.Steps,
        open: (String) -> InputStream?,
        missing: MutableList<String>,
        entryDone: (String) -> Unit = {},
    ): Int {
        val used = HashSet<String>()
        var entries = 0
        var failed = false
        // Closing the ZIP finishes it and releases its Deflater. The shield keeps that close from closing the
        // document's descriptor, and once the ZIP failed it drops what a close would still write: that document is
        // about to fail.
        val shield = object : FilterOutputStream(output.buffered(DocumentTransfer.CHUNK_BYTES)) {
            override fun write(b: Int) {
                if (!failed) out.write(b)
            }

            override fun write(b: ByteArray, off: Int, len: Int) {
                if (!failed) out.write(b, off, len)
            }

            override fun flush() {
                if (!failed) out.flush()
            }

            override fun close() = flush()
        }
        val zip = ZipOutputStream(shield)
        try {
            zip.setMethod(ZipOutputStream.DEFLATED)
            zip.setLevel(LEVEL)
            for ((index, path) in paths.withIndex()) {
                steps.check()
                val input = open(path)
                if (input == null) {
                    missing += path
                    continue
                }
                input.use {
                    val entry = ZipEntry(uniqueName(names[index], used))
                    val modified = File(path).lastModified()
                    if (modified > 0) entry.time = modified
                    zip.putNextEntry(entry)
                    copy(it, zip, steps)
                    zip.closeEntry()
                    entryDone(path) // its input still open, so what was read is checked on it
                }
                entries++
            }
            zip.close()
        } catch (e: Throwable) {
            failed = true
            try {
                zip.close()
            } catch (closing: Throwable) {
                // Already failing; the close only releases the Deflater. The first failure is the one reported.
                e.addSuppressed(closing)
            }
            throw e
        }
        return entries
    }

    /** Copy the one recording at [path] into [output] as it is: 1 when it was written, 0 when it is gone. */
    private fun writeOne(
        output: OutputStream,
        path: String,
        steps: DocumentTransfer.Steps,
        open: (String) -> InputStream?,
        missing: MutableList<String>,
    ): Int {
        steps.check()
        val input = open(path)
        if (input == null) {
            missing += path
            return 0
        }
        input.use { copy(it, output, steps) }
        output.flush()
        return 1
    }

    private fun copy(input: InputStream, output: OutputStream, steps: DocumentTransfer.Steps) {
        val buffer = ByteArray(DocumentTransfer.CHUNK_BYTES)
        while (true) {
            steps.check()
            val n = input.read(buffer)
            if (n < 0) {
                return
            }
            output.write(buffer, 0, n)
            steps.copied(n)
        }
    }

    private fun uniqueName(name: String, used: MutableSet<String>): String {
        if (used.add(name)) {
            return name
        }
        val dot = name.lastIndexOf('.').takeIf { it > name.lastIndexOf('/') } ?: name.length
        var copy = 2
        while (true) {
            val candidate = name.substring(0, dot) + " (${copy++})" + name.substring(dot)
            if (used.add(candidate)) {
                return candidate
            }
        }
    }

    /**
     * Counts what reaches the document, the length a regular file is cut back to, and refuses any write that would make
     * it [limit] bytes or more ([ZipTooLargeException]).
     */
    private class CountingOutputStream(private val target: OutputStream, private val limit: Long) : OutputStream() {
        var count = 0L
            private set

        override fun write(b: Int) {
            room(1)
            target.write(b)
            count++
        }

        override fun write(b: ByteArray, off: Int, len: Int) {
            room(len)
            target.write(b, off, len)
            count += len
        }

        private fun room(len: Int) {
            if (len > 0 && count >= limit - len) throw ZipTooLargeException()
        }

        override fun flush() = target.flush()
    }
}
