// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

package io.github.arancormonk.dsdneo

import android.content.Context
import android.security.keystore.KeyGenParameterSpec
import android.security.keystore.KeyProperties
import java.security.KeyStore
import java.security.UnrecoverableKeyException
import java.util.concurrent.Executors
import javax.crypto.Cipher
import javax.crypto.KeyGenerator
import javax.crypto.SecretKey
import javax.crypto.spec.GCMParameterSpec

/**
 * The saved RadioReference password on Android (#1160): [SavedPasswordVault] over an AES-256-GCM key in the Android
 * Keystore and the app's no-backup folder, which neither Android's backup nor a phone-to-phone transfer copies.
 *
 * Native code calls the four entry points from the Qt thread (android/decoder_host_android.cpp; R8 keeps them by
 * name). Only [exists] and [forget] touch storage there; the Keystore is used on a thread of its own, since it can take
 * long. Answers go back through [DsdNative.nativeSavedPassword]. What is logged is the outcome alone: never a value, a
 * username or an exception.
 */
object SavedPassword {
    private val worker by lazy {
        Executors.newSingleThreadExecutor { work -> Thread(work, "dsd-neo-sign-in-store").apply { isDaemon = true } }
    }
    private var vault: SavedPasswordVault? = null

    // No exception leaves these four: Qt would print it, and answers a failed call with false or nothing at all.

    /** True when it cannot tell, so Forget stays on offer. */
    @JvmStatic
    fun exists(context: Context): Boolean = try {
        vaultFor(context).exists()
    } catch (_: Exception) {
        true
    }

    /** False when the load was not taken, and no answer will come. */
    @JvmStatic
    fun load(context: Context, request: Int, username: String): Boolean = try {
        vaultFor(context).load(request, username)
        true
    } catch (_: Exception) {
        false
    }

    /**
     * False when the save was not taken, and no answer will come. [password] is UTF-8 and is overwritten here either way:
     * once used, or at once.
     */
    @JvmStatic
    fun save(context: Context, request: Int, username: String, password: ByteArray): Boolean = try {
        vaultFor(context).save(request, username, password)
        true
    } catch (_: Exception) {
        password.fill(0)
        false
    }

    @JvmStatic
    fun forget(context: Context): Boolean = try {
        val store = vaultFor(context)
        val had = store.exists()
        val gone = store.forget()
        if (had || !gone) {
            HostDiagnostics.submit(if (gone) "saved sign-in: removed" else "saved sign-in: could not be removed")
        }
        gone
    } catch (_: Exception) {
        false
    }

    @Synchronized
    private fun vaultFor(context: Context): SavedPasswordVault = vault
        ?: SavedPasswordVault(context.applicationContext.noBackupFilesDir, KeystoreSealer, worker, ::answer)
            .also { vault = it }

    private fun answer(request: Int, outcome: Int, password: ByteArray?) {
        when (outcome) {
            SavedPasswordVault.SAVED -> HostDiagnostics.submit("saved sign-in: stored")
            SavedPasswordVault.NOT_SAVED -> HostDiagnostics.submit("saved sign-in: could not be stored")
            SavedPasswordVault.UNREADABLE -> HostDiagnostics.submit("saved sign-in: not this account's or damaged, removed")
            SavedPasswordVault.NOT_REMOVED -> HostDiagnostics.submit("saved sign-in: could not be removed")
            SavedPasswordVault.UNAVAILABLE -> HostDiagnostics.submit("saved sign-in: could not be read now")
        }
        try {
            DsdNative.nativeSavedPassword(request, outcome, password)
        } catch (_: LinkageError) {
            HostDiagnostics.submit("saved sign-in: answer not delivered")
        }
    }

    /**
     * The key never leaves the Keystore. It asks for no screen lock: such a key is destroyed when the lock is reset and
     * cannot be made on a phone without one. StrongBox is not asked for either, being slower and often absent.
     */
    private object KeystoreSealer : SavedPasswordVault.Sealer {
        private const val PROVIDER = "AndroidKeyStore"
        private const val ALIAS = "rr_password_v1"
        private const val TRANSFORMATION = "AES/GCM/NoPadding"
        private const val TAG_BITS = 128

        // Opened anew for each use, so a retry does not go through a store that has just failed.
        private fun store(): KeyStore = KeyStore.getInstance(PROVIDER).apply { load(null) }

        private fun key(): SecretKey? = store().getKey(ALIAS, null) as SecretKey?

        private fun newKey(): SecretKey {
            val spec = KeyGenParameterSpec.Builder(
                ALIAS,
                KeyProperties.PURPOSE_ENCRYPT or KeyProperties.PURPOSE_DECRYPT,
            )
                .setBlockModes(KeyProperties.BLOCK_MODE_GCM)
                .setEncryptionPaddings(KeyProperties.ENCRYPTION_PADDING_NONE)
                .setKeySize(256)
                .build()
            return KeyGenerator.getInstance(KeyProperties.KEY_ALGORITHM_AES, PROVIDER).run {
                init(spec)
                generateKey()
            }
        }

        // The IV cannot repeat: seal() gives none, so the Keystore makes a random one for each encryption, and it refuses
        // a caller's (KeyGenParameterSpec's randomized encryption, on by default).
        // nosemgrep: kotlin.lang.security.gcm-detection.gcm-detection
        private fun gcm(): Cipher = Cipher.getInstance(TRANSFORMATION)

        override fun seal(plain: ByteArray, bound: ByteArray): SavedPasswordVault.Sealer.Sealed {
            val cipher = gcm()
            cipher.init(Cipher.ENCRYPT_MODE, key() ?: newKey())
            cipher.updateAAD(bound)
            val text = cipher.doFinal(plain)
            return SavedPasswordVault.Sealer.Sealed(cipher.iv, text)
        }

        override fun open(sealed: SavedPasswordVault.Sealer.Sealed, bound: ByteArray): ByteArray {
            val key = key() ?: throw UnrecoverableKeyException()
            val cipher = gcm()
            // The IV read back from the record, to decrypt only.
            // nosemgrep: kotlin.lang.security.gcm-detection.gcm-detection
            cipher.init(Cipher.DECRYPT_MODE, key, GCMParameterSpec(TAG_BITS, sealed.iv))
            cipher.updateAAD(bound)
            return cipher.doFinal(sealed.text)
        }

        override fun deleteKey() = store().deleteEntry(ALIAS)
    }
}
