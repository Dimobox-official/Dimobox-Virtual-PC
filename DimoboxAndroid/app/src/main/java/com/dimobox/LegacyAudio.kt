package com.dimobox

import android.media.AudioFormat
import android.media.AudioManager
import android.media.AudioTrack

// Android 5–7 не имеет AAudio. Также используется, если AAudio не смог открыть устройство.
internal object LegacyAudio {
    @Volatile private var running = false
    private var worker: Thread? = null

    @Synchronized fun start() {
        if (worker != null || !NativeBridge.needsLegacyAudio()) return
        running = true
        worker = Thread({
            var track: AudioTrack? = null
            try {
                val rate = 44100
                val size = AudioTrack.getMinBufferSize(rate, AudioFormat.CHANNEL_OUT_MONO, AudioFormat.ENCODING_PCM_16BIT)
                if (size <= 0) return@Thread
                @Suppress("DEPRECATION")
                val output = AudioTrack(AudioManager.STREAM_MUSIC, rate, AudioFormat.CHANNEL_OUT_MONO,
                    AudioFormat.ENCODING_PCM_16BIT, maxOf(size, 4096), AudioTrack.MODE_STREAM)
                track = output
                if (output.state != AudioTrack.STATE_INITIALIZED) return@Thread
                val pcm = ShortArray(1024)
                output.play()
                while (running && NativeBridge.fillLegacyAudio(pcm)) {
                    var offset = 0
                    while (running && offset < pcm.size) {
                        val n = output.write(pcm, offset, pcm.size - offset)
                        if (n <= 0) return@Thread
                        offset += n
                    }
                }
            } catch (_: IllegalStateException) {
                // Устройство звука стало недоступно; машина продолжает работать.
            } catch (_: IllegalArgumentException) {
                // Неподдерживаемые параметры на старой прошивке.
            } finally {
                try { track?.pause() } catch (_: IllegalStateException) { }
                track?.release()
            }
        }, "Dimobox AudioTrack").also { it.start() }
    }

    @Synchronized fun stop() {
        running = false
        worker?.join(1500)
        worker = null
    }
}
