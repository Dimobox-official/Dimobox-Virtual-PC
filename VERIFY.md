# Как проверить сборку / Verify a build

Откройте [Build and verify](https://github.com/Dimobox-official/Dimobox-Virtual-PC/actions/workflows/build.yml) и выберите успешный запуск ветки main. На странице показан точный коммит, использованный для сборки. Артефакт **verified-downloads** содержит Windows ZIP, отладочный APK для ARM64 и SHA256SUMS.txt. GitHub может потребовать вход в аккаунт для скачивания артефактов Actions.

Распакуйте архив артефакта Actions. Проверяйте аттестацию для конкретного файла внутри него:

    gh attestation verify Dimobox-Verification-Windows-x64.zip --repo Dimobox-official/Dimobox-Virtual-PC
    gh attestation verify Dimobox-Verification-Android-arm64-debug.apk --repo Dimobox-official/Dimobox-Virtual-PC

Для обычной проверки SHA-256 в PowerShell:

    Get-FileHash -Algorithm SHA256 .\Dimobox-Verification-Android-arm64-debug.apk

Сравните строку с SHA256SUMS.txt из того же запуска. Аттестация связывает файл с репозиторием, коммитом и процессом сборки. Журнал автоматических тестов доступен в том же запуске.

## Что входит в проверочные сборки

- Windows ZIP содержит эмулятор, менеджер ВМ и SDL2. Для этой сборки VirGL и установщик MSI не включены. В CI запускаются тесты ядра ПК.
- Android APK предназначен для ARM64, использует отладочную подпись и отдельный идентификатор com.dimobox.verification. В нём используются встроенные растровые шрифты. Оформление и часть гостевых шрифтов могут отличаться.
- Файлы из прежних GitHub Releases относятся к прежним сборкам. Используйте аттестацию только для файлов, опубликованных проверочным запуском Actions.

## English summary

Open the [Build and verify workflow](https://github.com/Dimobox-official/Dimobox-Virtual-PC/actions/workflows/build.yml), select a successful main run, and download **verified-downloads**. Verify the inner files with the GitHub CLI commands above. The Windows ZIP is a verification build without VirGL or an MSI. The ARM64 APK uses a debug signature and a separate application ID. Provenance for these files applies to the matching workflow run.
