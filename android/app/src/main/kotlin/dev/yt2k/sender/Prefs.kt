/* SPDX-License-Identifier: GPL-3.0-or-later */
package dev.yt2k.sender

import android.content.Context

data class AppConfig(
    val host: String,
    val streamPort: Int,
    val webPort: Int,
)

object Prefs {
    private const val FILE = "yt2k_prefs"
    private const val K_HOST = "host"
    private const val K_STREAM_PORT = "stream_port"
    private const val K_WEB_PORT = "web_port"

    fun load(ctx: Context): AppConfig {
        val sp = ctx.getSharedPreferences(FILE, Context.MODE_PRIVATE)
        return AppConfig(
            host = sp.getString(K_HOST, "") ?: "",
            streamPort = sp.getInt(K_STREAM_PORT, 9246),
            webPort = sp.getInt(K_WEB_PORT, 9248),
        )
    }

    fun save(ctx: Context, cfg: AppConfig) {
        ctx.getSharedPreferences(FILE, Context.MODE_PRIVATE).edit()
            .putString(K_HOST, cfg.host.trim())
            .putInt(K_STREAM_PORT, cfg.streamPort)
            .putInt(K_WEB_PORT, cfg.webPort)
            .apply()
    }
}
