// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

package io.github.arancormonk.dsdneo

import android.content.ClipData
import android.content.Context
import android.content.Intent
import android.net.Uri
import android.system.ErrnoException
import android.system.Os
import android.util.Log
import androidx.core.content.FileProvider
import java.io.File
import java.io.IOException
import java.nio.file.Files
import java.nio.file.LinkOption

/**
 * #940: its own provider, so only the I/Q capture folders (res/xml/captures_paths.xml) are ever served, and the call
 * recordings' provider stays as narrow as it was.
 */
class CapturesProvider : FileProvider()

/**
 * Sharing an I/Q capture (#940): its data file and its sidecar, read-only, straight from the capture's folder through
 * [CapturesProvider] to the app the user picks, with no copy. DecoderHostAndroid calls [offer] over JNI on the main
 * thread, right after the capture store selected the pair, and [offer] checks the pair again first.
 *
 * Delete stays allowed once the chooser is open: an app that opens a file after its capture was deleted gets an error.
 */
object CaptureShare {
    private const val TAG = "dsd-neo"

    /** The folder beside "Call recordings" in each root. Must match CaptureStore::kFolder and captures_paths.xml. */
    const val FOLDER = "IQ-captures"

    /**
     * The folder an earlier build made there, still listed by the capture store and so shared from too. Must match
     * CaptureStore::kLegacyFolder and captures_paths.xml.
     */
    const val LEGACY_FOLDER = "I-Q captures"

    /** The provider's authority after the package name, as in AndroidManifest.xml. */
    const val AUTHORITY_SUFFIX = ".captures"

    private const val MIME = "application/octet-stream"
    private val CAPTURE_FOLDER = Regex("^\\d{8}-\\d{6}Z-\\d{1,9}$")
    private val DATA_FILE = Regex("^dsdneo_\\d{8}_\\d{6}Z\\.iq$")

    /** The capture roots, as the capture store lists them: each storage's capture folder, then the earlier build's. */
    fun roots(context: Context): Array<String> = rootFolders(context).map(File::getPath).toTypedArray()

    /**
     * Offer the capture pair [paths] (its data file, then its sidecar), each still the file [selected] names (five
     * numbers per path: size, modification seconds and nanoseconds, device and inode as inspected), to another app
     * under [title], on the main thread.
     *
     * @return whether the chooser started; false when the pair is not one ([pair]), the provider refuses a file, or
     *     nothing can take it.
     */
    @JvmStatic
    fun offer(context: Context, paths: Array<String>, selected: LongArray, title: String): Boolean {
        return try {
            val files = pair(paths, selected, rootFolders(context))
                ?: throw IllegalArgumentException("not a capture pair as it was selected")
            val authority = context.packageName + AUTHORITY_SUFFIX
            val uris = files.map { FileProvider.getUriForFile(context, authority, it) }
            context.startActivity(Intent.createChooser(sendIntent(uris, title), title).apply {
                addFlags(Intent.FLAG_ACTIVITY_NEW_TASK or Intent.FLAG_GRANT_READ_URI_PERMISSION)
            })
            true
        } catch (e: Exception) {
            Log.w(TAG, "could not share an I/Q capture", e)
            false
        }
    }

    /** Both files as one send: every URI in the stream list and in the clip, so the read grant covers each. */
    internal fun sendIntent(uris: List<Uri>, title: String): Intent = Intent(Intent.ACTION_SEND_MULTIPLE).apply {
        type = MIME
        putParcelableArrayListExtra(Intent.EXTRA_STREAM, ArrayList(uris))
        putExtra(Intent.EXTRA_SUBJECT, title)
        clipData = ClipData.newRawUri(title, uris[0]).apply {
            for (uri in uris.drop(1)) addItem(ClipData.Item(uri))
        }
        addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION)
    }

    /**
     * [paths] as the files to share when they are a capture pair as the store lists one: a data file
     * `dsdneo_<date>_<time>Z.iq` and its `.iq.json` beside it, both regular files and no links, in a capture folder
     * (no link) directly inside one of [roots], each with the size, modification time, device and inode [selected]
     * names; else null.
     */
    internal fun pair(paths: Array<String>, selected: LongArray, roots: List<File>): List<File>? {
        if (paths.size != 2 || selected.size != 10) {
            return null
        }
        val data = File(paths[0])
        val sidecar = File(paths[1])
        val folder = data.parentFile
        if (!data.isAbsolute || !DATA_FILE.matches(data.name) || sidecar.name != data.name + ".json" ||
            folder == null || sidecar.parentFile != folder || !CAPTURE_FOLDER.matches(folder.name)
        ) {
            return null
        }
        return try {
            if (Files.isSymbolicLink(folder.toPath()) || !inside(folder, roots)) {
                return null
            }
            val files = listOf(data, sidecar)
            val same = files.withIndex().all { (index, file) -> asSelected(file, selected, index) }
            if (same) files.map { it.toPath().toRealPath().toFile() } else null
        } catch (e: IOException) {
            null
        }
    }

    /** Whether [folder]'s real path is directly inside one of [roots]' real paths. */
    private fun inside(folder: File, roots: List<File>): Boolean {
        val real = folder.toPath().toRealPath()
        return roots.any { root ->
            val top = try {
                root.toPath().toRealPath()
            } catch (_: IOException) {
                null
            }
            top != null && real.parent == top
        }
    }

    /** Whether [file] is a regular file, not a link, with the size and modification time [selected] names for it. */
    private fun asSelected(file: File, selected: LongArray, index: Int): Boolean {
        if (!Files.isRegularFile(file.toPath(), LinkOption.NOFOLLOW_LINKS)) {
            return false
        }
        val stat = try {
            Os.lstat(file.path)
        } catch (e: ErrnoException) {
            return false
        }
        // Five numbers a file: size, time (seconds, nanoseconds), then the device and inode the capture store
        // inspected, so a file put in its place since with the same size and time is not offered.
        val at = index * 5
        return stat.st_size == selected[at] && stat.st_mtim.tv_sec == selected[at + 1] &&
            stat.st_mtim.tv_nsec == selected[at + 2] && stat.st_dev == selected[at + 3] &&
            stat.st_ino == selected[at + 4]
    }

    private fun rootFolders(context: Context): List<File> {
        val bases = RecordingShare.baseFolders(context)
        return bases.map { File(it, FOLDER) } + bases.map { File(it, LEGACY_FOLDER) }
    }
}
