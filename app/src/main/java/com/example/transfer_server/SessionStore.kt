package com.example.transfer_server

import android.content.Context
import android.security.keystore.KeyGenParameterSpec
import android.security.keystore.KeyProperties
import android.util.Base64
import org.json.JSONObject
import java.nio.charset.StandardCharsets
import java.security.KeyStore
import javax.crypto.Cipher
import javax.crypto.KeyGenerator
import javax.crypto.SecretKey
import javax.crypto.spec.GCMParameterSpec

data class SessionRecord(val token: String, val username: String, val timeoutSeconds: Int)

/** Stores only the resumable token, encrypted with an app-local Android Keystore AES-GCM key. */
object SessionStore {
    private const val PREFS = "HuangQuicPrefs"
    private const val BLOB = "session_record_v2"
    private const val LEGACY_TOKEN = "session_token"
    private const val KEY_ALIAS = "zhiauth_session_v2"

    @Synchronized
    fun migrateLegacy(context: Context) {
        val prefs = context.getSharedPreferences(PREFS, Context.MODE_PRIVATE)
        val encrypted = prefs.getString(BLOB, null)
        val legacy = prefs.getString(LEGACY_TOKEN, "").orEmpty()
        if (encrypted.isNullOrEmpty() && legacy.isNotEmpty()) {
            save(
                context,
                legacy,
                prefs.getString("user", "").orEmpty(),
                prefs.getInt("session_timeout_seconds", 120)
            )
        }
        prefs.edit().remove(LEGACY_TOKEN).remove("pass").remove("session_timeout_seconds").commit()
    }

    @Synchronized
    fun load(context: Context): SessionRecord? {
        val prefs = context.getSharedPreferences(PREFS, Context.MODE_PRIVATE)
        val encoded = prefs.getString(BLOB, null) ?: return null
        return try {
            val packed = Base64.decode(encoded, Base64.NO_WRAP)
            require(packed.size > 12 + 16)
            val iv = packed.copyOfRange(0, 12)
            val ciphertext = packed.copyOfRange(12, packed.size)
            val cipher = Cipher.getInstance("AES/GCM/NoPadding")
            cipher.init(Cipher.DECRYPT_MODE, getOrCreateKey(), GCMParameterSpec(128, iv))
            val json = JSONObject(String(cipher.doFinal(ciphertext), StandardCharsets.UTF_8))
            SessionRecord(
                token = json.getString("token"),
                username = json.optString("username", ""),
                timeoutSeconds = json.optInt("timeout_seconds", 120).coerceIn(1, 86400)
            )
        } catch (_: Exception) {
            clear(context)
            null
        }
    }

    @Synchronized
    fun save(context: Context, token: String, username: String, timeoutSeconds: Int) {
        require(token.isNotBlank())
        val json = JSONObject()
            .put("token", token)
            .put("username", username)
            .put("timeout_seconds", timeoutSeconds.coerceIn(1, 86400))
            .toString()
            .toByteArray(StandardCharsets.UTF_8)
        val cipher = Cipher.getInstance("AES/GCM/NoPadding")
        cipher.init(Cipher.ENCRYPT_MODE, getOrCreateKey())
        val packed = cipher.iv + cipher.doFinal(json)
        context.getSharedPreferences(PREFS, Context.MODE_PRIVATE).edit()
            .putString(BLOB, Base64.encodeToString(packed, Base64.NO_WRAP))
            .putString("user", username)
            .remove(LEGACY_TOKEN)
            .remove("pass")
            .remove("session_timeout_seconds")
            .commit()
    }

    @Synchronized
    fun clear(context: Context) {
        context.getSharedPreferences(PREFS, Context.MODE_PRIVATE).edit()
            .remove(BLOB)
            .remove(LEGACY_TOKEN)
            .remove("pass")
            .remove("session_timeout_seconds")
            .remove("user")
            .commit()
    }

    private fun getOrCreateKey(): SecretKey {
        val store = KeyStore.getInstance("AndroidKeyStore").apply { load(null) }
        val existing = store.getKey(KEY_ALIAS, null) as? SecretKey
        if (existing != null) return existing

        val generator = KeyGenerator.getInstance(KeyProperties.KEY_ALGORITHM_AES, "AndroidKeyStore")
        val spec = KeyGenParameterSpec.Builder(
            KEY_ALIAS,
            KeyProperties.PURPOSE_ENCRYPT or KeyProperties.PURPOSE_DECRYPT
        )
            .setBlockModes(KeyProperties.BLOCK_MODE_GCM)
            .setEncryptionPaddings(KeyProperties.ENCRYPTION_PADDING_NONE)
            .setRandomizedEncryptionRequired(true)
            .build()
        generator.init(spec)
        return generator.generateKey()
    }
}
