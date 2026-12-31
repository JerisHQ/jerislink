/bin/bash <<'E'
A=$HOME/Applications/JerisLink.app; S="$HOME/Library/Application Support/JerisLink/video-settings.plist"; T=$HOME/lab/by-hand.txt; a=$(sed -n 1p "$T") s=$(sed -n 2p "$T")
whole() { (cd "${1%/*}" && find "${1##*/}" -type f | LC_ALL=C sort | while IFS= read -r f; do shasum -a 256 "$f" || exit 1; done | shasum -a 256 | cut -c1-64); }
[ ! -e "$A" ] || { echo '4  STOP'; exit; }
if ditto "$a" "$A" && [ "$(whole "$A")" = $OLD_APP ] && codesign --verify --strict --deep "$A" && cp "$s" "$S" && [ "$(shasum -a 256 "$S" | cut -c1-64)" = $OLD_SETTINGS ]
then echo '4 OK 298b339 '; else echo '4  STOP'; fi
E
