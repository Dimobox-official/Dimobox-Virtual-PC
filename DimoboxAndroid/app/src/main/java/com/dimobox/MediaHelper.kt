package com.dimobox

import android.graphics.Bitmap
import android.graphics.BitmapFactory
import android.media.MediaCodec
import android.media.MediaExtractor
import android.media.MediaFormat
import android.media.MediaMetadataRetriever
import android.os.Build
import java.nio.ByteOrder

// Декодеры Android для программ оболочки Dimobox Core (вызываются из ядра через JNI, PcMedia.cpp)
object MediaHelper {
    // [ширина, высота, пиксели ARGB...]
    @JvmStatic
    fun decodeImage(path: String): IntArray? = try {
        val bounds = BitmapFactory.Options().apply { inJustDecodeBounds = true }
        BitmapFactory.decodeFile(path, bounds)
        var sample = 1
        while (bounds.outWidth / sample > 4096 || bounds.outHeight / sample > 4096) sample *= 2
        val bmp = BitmapFactory.decodeFile(path, BitmapFactory.Options().apply { inSampleSize = sample }) ?: null
        bmp?.let { pack(it) }
    } catch (e: Throwable) {
        null
    }

    private fun pack(bmp: Bitmap): IntArray {
        val w = bmp.width
        val h = bmp.height
        val out = IntArray(2 + w * h)
        out[0] = w
        out[1] = h
        bmp.getPixels(out, 2, w, 0, 0, w, h)
        return out
    }

    // [частота (2 short), отсчёты моно...]
    @JvmStatic
    fun decodeAudio(path: String): ShortArray? {
        val extractor = MediaExtractor()
        var codec: MediaCodec? = null
        try {
            extractor.setDataSource(path)
            var track = -1
            for (i in 0 until extractor.trackCount) {
                if (extractor.getTrackFormat(i).getString(MediaFormat.KEY_MIME)?.startsWith("audio/") == true) { track = i; break }
            }
            if (track < 0) return null
            extractor.selectTrack(track)
            val format = extractor.getTrackFormat(track)
            var rate = format.getInteger(MediaFormat.KEY_SAMPLE_RATE)
            var channels = format.getInteger(MediaFormat.KEY_CHANNEL_COUNT)
            codec = MediaCodec.createDecoderByType(format.getString(MediaFormat.KEY_MIME)!!)
            codec.configure(format, null, null, 0)
            codec.start()

            val out = ShortArrayBuilder()
            val info = MediaCodec.BufferInfo()
            var inputDone = false
            var guard = 0
            while (guard++ < 2_000_000) {
                if (!inputDone) {
                    val i = codec.dequeueInputBuffer(5000)
                    if (i >= 0) {
                        val buf = codec.getInputBuffer(i)!!
                        val n = extractor.readSampleData(buf, 0)
                        if (n < 0) {
                            codec.queueInputBuffer(i, 0, 0, 0, MediaCodec.BUFFER_FLAG_END_OF_STREAM)
                            inputDone = true
                        } else {
                            codec.queueInputBuffer(i, 0, n, extractor.sampleTime, 0)
                            extractor.advance()
                        }
                    }
                }
                val o = codec.dequeueOutputBuffer(info, 5000)
                if (o == MediaCodec.INFO_OUTPUT_FORMAT_CHANGED) {
                    rate = codec.outputFormat.getInteger(MediaFormat.KEY_SAMPLE_RATE)
                    channels = codec.outputFormat.getInteger(MediaFormat.KEY_CHANNEL_COUNT)
                } else if (o >= 0) {
                    val buf = codec.getOutputBuffer(o)!!.order(ByteOrder.LITTLE_ENDIAN).asShortBuffer()
                    val frames = buf.remaining() / channels.coerceAtLeast(1)
                    for (f in 0 until frames) {
                        var sum = 0
                        for (c in 0 until channels) sum += buf.get()
                        out.add((sum / channels.coerceAtLeast(1)).toShort())
                    }
                    codec.releaseOutputBuffer(o, false)
                    if (info.flags and MediaCodec.BUFFER_FLAG_END_OF_STREAM != 0) break
                    if (out.size > rate * 60 * 20) break
                }
            }
            val result = ShortArray(2 + out.size)
            result[0] = (rate and 0xFFFF).toShort()
            result[1] = (rate shr 16).toShort()
            System.arraycopy(out.data, 0, result, 2, out.size)
            return result
        } catch (e: Throwable) {
            return null
        } finally {
            try { codec?.stop(); codec?.release() } catch (_: Throwable) {}
            extractor.release()
        }
    }

    private class ShortArrayBuilder {
        var data = ShortArray(1 shl 16)
        var size = 0
        fun add(v: Short) {
            if (size == data.size) data = data.copyOf(size * 2)
            data[size++] = v
        }
    }

    // браузер оболочки: страница целиком (до 8 МБ); заголовок "код\nтип\nадрес\nошибка\n" + 0 + тело
    @JvmStatic
    fun fetch(url: String): ByteArray {
        var status = 0
        var type = ""
        var finalUrl = url
        var error = ""
        var body = ByteArray(0)
        try {
            var target = java.net.URL(url)
            var conn: java.net.HttpURLConnection
            var hops = 0
            while (true) {
                conn = target.openConnection() as java.net.HttpURLConnection
                conn.connectTimeout = 10000
                conn.readTimeout = 15000
                conn.instanceFollowRedirects = true
                conn.setRequestProperty("User-Agent", "Mozilla/5.0 (Linux; Android) DimoboxBrowser/2.1")
                conn.setRequestProperty("Accept", "text/html,text/plain,image/*,*/*")
                conn.setRequestProperty("Accept-Language", "ru,en;q=0.8")
                status = conn.responseCode
                // http <-> https перенаправления Java сама не делает
                val loc = conn.getHeaderField("Location")
                if (status in 300..399 && loc != null && hops++ < 6) {
                    target = java.net.URL(target, loc)
                    conn.disconnect()
                    continue
                }
                break
            }
            type = conn.contentType ?: ""
            finalUrl = conn.url.toString()
            val stream = if (status >= 400) conn.errorStream else conn.inputStream
            if (stream != null) {
                val out = java.io.ByteArrayOutputStream()
                val buf = ByteArray(65536)
                while (out.size() < 8 * 1024 * 1024) {
                    val n = stream.read(buf)
                    if (n < 0) break
                    out.write(buf, 0, n)
                }
                stream.close()
                body = out.toByteArray()
            }
            conn.disconnect()
        } catch (e: Throwable) {
            error = e.javaClass.simpleName + ": " + (e.message ?: "")
        }
        val head = "$status\n$type\n$finalUrl\n${error.replace('\n', ' ')}\n".toByteArray(Charsets.UTF_8)
        val result = ByteArray(head.size + 1 + body.size)
        System.arraycopy(head, 0, result, 0, head.size)
        System.arraycopy(body, 0, result, head.size + 1, body.size)
        return result
    }

    private var retriever: MediaMetadataRetriever? = null
    private var retrieverPath = ""
    private var duration = 0L

    // [ширина, высота, длительность мс, пиксели...]
    @JvmStatic
    @Synchronized
    fun videoFrame(path: String, timeMs: Long, maxWidth: Int): IntArray? = try {
        if (retriever == null || retrieverPath != path) {
            retriever?.release()
            retriever = MediaMetadataRetriever().apply { setDataSource(path) }
            retrieverPath = path
            duration = retriever!!.extractMetadata(MediaMetadataRetriever.METADATA_KEY_DURATION)?.toLongOrNull() ?: 0
        }
        val r = retriever!!
        val us = timeMs * 1000
        val bmp = if (Build.VERSION.SDK_INT >= 27) r.getScaledFrameAtTime(us, MediaMetadataRetriever.OPTION_CLOSEST, maxWidth, maxWidth)
        else r.getFrameAtTime(us, MediaMetadataRetriever.OPTION_CLOSEST)?.let {
            if (it.width > maxWidth) Bitmap.createScaledBitmap(it, maxWidth, it.height * maxWidth / it.width, true) else it
        }
        bmp?.let {
            val p = pack(it)
            val out = IntArray(p.size + 1)
            out[0] = p[0]; out[1] = p[1]; out[2] = duration.toInt()
            System.arraycopy(p, 2, out, 3, p.size - 2)
            out
        }
    } catch (e: Throwable) {
        null
    }

    // Потоковая загрузка магазина с проверяемым лимитом и отменой.
    @JvmStatic
    fun download(url: String, path: String, limit: Long): String {
        var connection: java.net.HttpURLConnection? = null
        return try {
            var target = java.net.URL(url)
            var hops = 0
            while (true) {
                require(target.protocol == "https") { "Требуется HTTPS" }
                val conn = target.openConnection() as java.net.HttpURLConnection
                connection = conn
                conn.connectTimeout = 10000
                conn.readTimeout = 15000
                conn.instanceFollowRedirects = false
                conn.setRequestProperty("User-Agent", "DimoboxAppStore/1.0")
                val status = conn.responseCode
                if (status in 300..399) {
                    require(hops++ < 6) { "Слишком много перенаправлений" }
                    val location = conn.getHeaderField("Location") ?: error("Пустое перенаправление")
                    target = java.net.URL(target, location)
                    conn.disconnect()
                    continue
                }
                require(status == 200) { "HTTP $status" }
                break
            }
            connection!!.inputStream.use { input ->
                java.io.FileOutputStream(path).use { output ->
                    val buffer = ByteArray(65536)
                    var total = 0L
                    while (true) {
                        val n = input.read(buffer)
                        if (n < 0) break
                        require(n.toLong() <= limit - total) { "Превышен размер файла" }
                        output.write(buffer, 0, n)
                        total += n
                        check(NativeBridge.downloadProgress(total, limit)) { "Загрузка отменена" }
                    }
                }
            }
            ""
        } catch (e: Exception) {
            e.message ?: "Ошибка загрузки"
        } finally {
            connection?.disconnect()
        }
    }
}
