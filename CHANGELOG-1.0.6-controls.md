# 1.0.6-controls — correções sobre a 1.0.5-controls

Arquivos alterados: `src/touch_pad.c`, `src/pc_menu.c`, `packaging/android/AndroidManifest.xml` (versionCode 1006).

## Build and validation (2026-11-28)

- Android arm64 APK build completed successfully with Android SDK 35 and NDK 27.2.12479018.
- Package metadata: versionCode 1006, versionName 1.0.6-controls, target SDK 35.
- APK signing verified with APK Signature Scheme v3.
- Host harness: 600 frames; 0 pixel mismatches versus full redraw. Post-fade and cutscene checks also had 0 mismatches. Flicker test produced 0 profile switches. During cutscene, A is ignored and Start remains tappable.
- Local harness measurement: 0.68 ms/frame (includes the reference comparison) and 0.05 Mpx/frame uploaded. This is not a direct comparison against the original build.
- APK SHA-256: a69ff7d6db77c35071f9180e07df74668cef43fd90e394de2fe55609a74fe54
- On-device testing remains pending; no Android device was connected during this build.
