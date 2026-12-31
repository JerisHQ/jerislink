#!/bin/bash
# Temporary: finds what the menu bar shows while somebody captures the screen.
perl -e 'alarm 60; exec @ARGV' osascript <<'OSA' 2>&1 | head -200
tell application "System Events"
  set out to ""
  repeat with p in (every process)
    set pn to name of p
    try
      repeat with b in (menu bars of p)
        repeat with m in (menu bar items of b)
          set d to ""
          try
            set d to description of m
          end try
          set n to ""
          try
            set n to (name of m) as text
          end try
          if pn is in {"ControlCenter", "SystemUIServer", "WindowManager", "screencaptureui", "replayd"} or (count of menu bars of p) > 1 then
            set out to out & pn & " | " & n & " | " & d & " | " & ((position of m) as text) & linefeed
          end if
        end repeat
      end repeat
    end try
  end repeat
  return out
end tell
OSA
echo "== processes that may draw it"; ps -axo pid,command | grep -iE 'controlcenter|systemui|replayd|screencaptureui|ScreenSharing|captureui' | grep -v grep | cut -c1-160
