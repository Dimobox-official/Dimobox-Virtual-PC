package com.dimobox

import android.os.Bundle
import android.view.View
import androidx.appcompat.app.AppCompatActivity

// Экран приветствия при первом запуске: создать ВМ, импортировать ВМ или пропустить. Показывается один раз
class WelcomeActivity : AppCompatActivity() {
    override fun onCreate(savedInstanceState: Bundle?) {
        Themes.apply(this)
        super.onCreate(savedInstanceState)
        setContentView(R.layout.activity_welcome)
        Global.setWelcomeShown(this)
        // кнопка «Назад» здесь равна «Пропустить»: результат по умолчанию — RESULT_CANCELED
        findViewById<View>(R.id.welcomeCreate).setOnClickListener { setResult(RESULT_CREATE); finish() }
        findViewById<View>(R.id.welcomeImport).setOnClickListener { setResult(RESULT_IMPORT); finish() }
        findViewById<View>(R.id.welcomeSkip).setOnClickListener { finish() }
    }

    companion object {
        const val RESULT_CREATE = RESULT_FIRST_USER
        const val RESULT_IMPORT = RESULT_FIRST_USER + 1
    }
}
