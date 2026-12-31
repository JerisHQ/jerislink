/bin/bash <<'E'
B=$HOME/lab/backup; T=$HOME/lab/by-hand.txt; a= s=
whole() { (cd "${1%/*}" && find "${1##*/}" -type f | LC_ALL=C sort | while IFS= read -r f; do shasum -a 256 "$f" || exit 1; done | shasum -a 256 | cut -c1-64); }
for x in "$B"/probe-*/JerisLink.app "$B"/probe-*/copy/JerisLink.app $HOME/lab/builds/old-main/JerisLink.app "$B"/*/JerisLink.app "$B"/*/copy/JerisLink.app; do
  [ -d "$x" ] && [ "$(whole "$x")" = $OLD_APP ] && codesign --verify --strict --deep "$x" && a=$x && break; done
for x in "$B"/*-state/video-settings.plist; do [ "$(shasum -a 256 "$x" | cut -c1-64)" = $OLD_SETTINGS ] && s=$x && break; done
if [ -n "$a" ] && [ -n "$s" ] && printf '%s\n' "$a" "$s" > "$T"
then echo "2 OK  STOP$a  $s"; else rm -f "$T"; echo '2  STOP'; fi
E
