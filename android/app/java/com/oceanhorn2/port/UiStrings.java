package com.oceanhorn2.port;

/* Entry point for launcher UI localization.
 * L10nTable.java is generated at build time by scripts/m5/gen_l10n.py:
 *   - default build: pass-through (English only, zero translation strings in the APK)
 *   - -Zh build: Chinese translation table compiled into the APK
 */
final class UiStrings {
    private UiStrings() {}

    static String t(String en) {
        return L10nTable.get(en);
    }
}
