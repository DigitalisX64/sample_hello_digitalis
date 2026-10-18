package com.example.hellojnihook

import android.os.Bundle
import android.widget.TextView
import androidx.appcompat.app.AppCompatActivity
import com.example.hellodigitalis.hellojnihook.R
import java.io.ByteArrayOutputStream

class MainActivity : AppCompatActivity() {

    @Volatile
    private var guestCallArgument = 0

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        setContentView(R.layout.activity_main)

        // A plain Java OutputStream, so Bitmap.compress() goes through libhwui's
        // SkJavaOutputStream, whose write() dispatches CallVoidMethodV from host
        // code -- the same table slot the native side hooks.
        val sink = ByteArrayOutputStream()
        val report = StringBuilder(probeJniTableHook(sink))

        report.append(
            if (guestCallArgument == 1234) "PASS hooked call delivered its argument\n"
            else "FAIL hooked call delivered its argument (got $guestCallArgument, want 1234)\n"
        )
        val jpeg = sink.toByteArray()
        // 0xFF 0xD8 is the JPEG start-of-image marker: the host encoder really
        // did write through the Java stream, rather than silently producing
        // nothing.
        val wroteJpeg = jpeg.size > 2 &&
            jpeg[0] == 0xFF.toByte() && jpeg[1] == 0xD8.toByte()
        report.append(
            if (wroteJpeg) "PASS host encoder wrote a JPEG (${jpeg.size} bytes)\n"
            else "FAIL host encoder wrote a JPEG (${jpeg.size} bytes)\n"
        )

        findViewById<TextView>(R.id.sample_text).text = report.toString()
    }

    // Called from native code through the hooked CallVoidMethodV slot.
    @Suppress("unused")
    fun noteGuestCall(value: Int) {
        guestCallArgument = value
    }

    external fun probeJniTableHook(outputStream: java.io.OutputStream): String

    companion object {
        init {
            System.loadLibrary("hellojnihook")
        }
    }
}
