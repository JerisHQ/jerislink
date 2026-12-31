#!/bin/bash
# Temporary: opens Control Center while somebody captures the screen, says what is in it, and presses what stops the sharing.
dump() {
  echo "== $1"; perl -e 'alarm 90; exec @ARGV' osascript <<'OSA' 2>&1 | head -150
on txt(x)
  try
    return x as text
  on error
    return "-"
  end try
end txt
tell application "System Events" to tell process "ControlCenter"
  set out to "windows " & (count of windows) & linefeed
  repeat with w in windows
    repeat with e in (entire contents of w)
      try
        set {x, y} to position of e
        set {a, b} to size of e
        set out to out & (role of e) & " | " & my txt(title of e) & " | " & my txt(name of e) & " | " & my txt(description of e) & " | " & my txt(value of e) & " | " & my txt(value of attribute "AXIdentifier" of e) & " | " & x & "," & y & " " & a & "x" & b & " | " & my txt(name of actions of e) & linefeed
      end try
    end repeat
  end repeat
  return out
end tell
OSA
  screencapture -x "$1.png"
}
press() {                                       # press <words>: the first thing whose words have one of them
  perl -e 'alarm 60; exec @ARGV' osascript - "$@" <<'OSA' 2>&1
on run argv
  tell application "System Events" to tell process "ControlCenter"
    repeat with w in windows
      repeat with e in (entire contents of w)
        set t to ""
        repeat with a in {"AXTitle", "AXDescription", "AXValue", "AXIdentifier", "AXHelp"}
          try
            set t to t & " " & ((value of attribute (contents of a) of e) as text)
          end try
        end repeat
        repeat with word in argv
          if t contains (word as text) then
            set {x, y} to position of e
            set {a, b} to size of e
            try
              if (name of actions of e) contains "AXPress" then
                perform action "AXPress" of e
                return "pressed " & (role of e) & t & " at " & x & "," & y
              end if
            end try
            click at {x + a div 2, y + b div 2}
            return "clicked " & (role of e) & t & " at " & x & "," & y
          end if
        end repeat
      end repeat
    end repeat
    return "nothing with these words"
  end tell
end run
OSA
}
perl -e 'alarm 30; exec @ARGV' osascript -e 'tell application "System Events" to tell process "ControlCenter" to click (first menu bar item of menu bar 1 whose description starts with "Control Center")' 2>&1
sleep 2; dump cc1
press 'Stop Sharing' 'Stop' || true; sleep 2; dump cc2; tail -3 probe.txt; grep REPORT probe.txt
press 'SharingProbe' 'Screen Recording' 'System Audio' 'recording' || true; sleep 2; dump cc3
press 'Stop Sharing' 'Stop' || true; sleep 3; dump cc4; tail -3 probe.txt; grep REPORT probe.txt
