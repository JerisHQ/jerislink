#!/bin/bash
# Temporary: opens Control Center while somebody captures the screen, says what is in it, and presses what stops the sharing.
limit() { perl -e 'alarm shift; exec @ARGV' "$@"; }
dump() {
  echo "== $1"; screencapture -x "$1.png"; limit 90 osascript <<'OSA' 2>&1 | head -120
tell application "System Events"
  set out to ""
  repeat with pn in {"ControlCenter", "SystemUIServer", "UserNotificationCenter"}
    if exists process pn then
      tell process pn
        set out to out & pn & " windows " & (count of windows) & linefeed
        repeat with w in windows
          repeat with e in (entire contents of w)
            set l to ""
            try
              set l to role of e
            end try
            repeat with a in {"AXTitle", "AXDescription", "AXValue", "AXIdentifier", "AXHelp"}
              try
                set l to l & " | " & ((value of attribute (contents of a) of e) as text)
              on error
                set l to l & " | -"
              end try
            end repeat
            try
              set {x, y} to position of e
              set {a1, b1} to size of e
              set l to l & " | " & x & "," & y & " " & a1 & "x" & b1
            end try
            set out to out & l & linefeed
          end repeat
        end repeat
      end tell
    end if
  end repeat
  return out
end tell
OSA
}
at() { echo "click at $1"; limit 20 osascript -e "tell application \"System Events\" to click at {$1}" 2>&1; }
center() { limit 30 osascript -e 'tell application "System Events" to tell process "ControlCenter" to click (first menu bar item of menu bar 1 whose description starts with "Control Center")' 2>&1; sleep 2; }
said() { grep REPORT "$1"; tail -1 "$1"; }
center; at '864, 50'; sleep 2; dump "$1-1"
at '864, 50'; sleep 2; dump "$1-2"; said "$1.txt"
