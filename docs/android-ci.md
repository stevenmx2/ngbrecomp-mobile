# Android release CI

Run the manual Android release APK workflow after configuring repository Actions secrets:
- NGB_XBE_URL: private HTTPS download URL for your legally owned retail USA default.xbe; never commit it.
- NGB_XBE_SHA256: SHA-256 of that executable.
- NGB_KEYSTORE_BASE64: base64 of a persistent Android signing keystore.
- NGB_KEYSTORE_PASSWORD and NGB_KEY_ALIAS: password and alias.
- NGB_KEY_PASSWORD (optional): private key password if different.

Keep the keystore backed up. Existing installations signed with a different certificate cannot update in place. Only distribute builds you have the right to distribute. The original executable, generated sources and key are not published as artifacts. Arcade programs need separate generated code and are not included by this workflow. Use the O2 input for a baseline comparison. The upstream sync is manual because local commits diverge from upstream.
