#!/bin/bash
# Build the app without Gradle. usage: build.sh <sdk dir with android-15 (build tools) and android-34> <key store> <out.apk>
set -euo pipefail
SDK=$1; KEY=$2; OUT=$3; A=$(cd "$(dirname "$0")" && pwd); T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
BT=$SDK/android-15; JAR=$SDK/android-34/android.jar
"$BT/aapt2" compile --dir "$A/res" -o "$T/res.zip"
"$BT/aapt2" link -o "$T/app.apk" -I "$JAR" --manifest "$A/AndroidManifest.xml" "$T/res.zip"
javac -nowarn -source 11 -target 11 -classpath "$JAR" -d "$T/cls" $(find "$A/src" -name '*.java') 2>&1 | grep -v '^warning\|^Note\|^[0-9]* warning' || true
"$BT/d8" --release --min-api 29 --lib "$JAR" --output "$T" $(find "$T/cls" -name '*.class')
(cd "$T" && python3 -I -c "import zipfile; zipfile.ZipFile('app.apk','a',zipfile.ZIP_DEFLATED).write('classes.dex')")
"$BT/zipalign" -f 4 "$T/app.apk" "$T/aligned.apk"
# a key of your own, made once: Android only accepts updates signed with the same key
[ -f "$KEY" ] || keytool -genkeypair -keystore "$KEY" -storepass quest2linux -alias app -keyalg RSA -keysize 2048 -validity 10000 -dname CN=quest2linux 2>/dev/null
"$BT/apksigner" sign --ks "$KEY" --ks-pass pass:quest2linux --out "$OUT" "$T/aligned.apk"
"$BT/apksigner" verify "$OUT" && echo "built $OUT"
