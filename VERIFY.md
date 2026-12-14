# Verify a build

Download the files from the [verification prerelease](https://github.com/Dimobox-official/Dimobox-Virtual-PC/releases/tag/verification-2026-12-14-a0b082d). To find later builds, open [Build and verify](https://github.com/Dimobox-official/Dimobox-Virtual-PC/actions/workflows/build.yml), select a successful main run, and download **verified-downloads**. Each run lists its source commit and test logs. GitHub may require an account to download Actions artifacts.

If you downloaded the Actions artifact, extract its outer archive first. Verify each exact file with GitHub CLI:

    gh attestation verify Dimobox-Verification-Windows-x64.zip --repo Dimobox-official/Dimobox-Virtual-PC
    gh attestation verify Dimobox-Verification-Android-arm64-debug.apk --repo Dimobox-official/Dimobox-Virtual-PC

To check a SHA-256 digest with PowerShell:

    Get-FileHash -Algorithm SHA256 .\Dimobox-Verification-Android-arm64-debug.apk

Compare the digest with SHA256SUMS.txt from the same run or verification release. The attestation links each file to the repository, commit, and build workflow.

## What the verification builds contain

- The Windows ZIP includes the emulator, VM manager, and SDL2. It builds without VirGL or an MSI installer. The workflow runs PC core regression tests.
- The ARM64 APK uses debug signing, the separate application ID com.dimobox.verification, and built-in bitmap fonts. Some UI and guest fonts may look different.
- Attestations apply to the exact verification files produced by the matching Actions run.
