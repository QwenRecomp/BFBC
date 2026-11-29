# tools/gamepad_record.ps1 - record what a gamepad player actually does, with timing.
#
# Why this reads XInput rather than the game: the ReXGlue input system feeds the guest controller state from
# host drivers (src/input/sdl or src/input/xinput, chosen by --input_backend). Either way the physical device
# is an ordinary XInput device that any host process can poll, so an outside recorder sees the same state the
# title sees, without touching the game or its build.
#
# Usage:
#   pwsh -File tools\gamepad_record.ps1                       # waits for bfbc to start, records until it exits
#   pwsh -File tools\gamepad_record.ps1 -Tag demo -Hz 60      # named session, different poll rate
#   pwsh -File tools\gamepad_record.ps1 -Seconds 120          # hard limit
#   pwsh -File tools\gamepad_record.ps1 -WaitForProcess ''    # start immediately, stop on Ctrl+C
#
# Writes two files into out\input\:
#   <tag>.csv          raw changed samples: t_ms, packet, buttons (hex), lt, rt, lx, ly, rx, ry
#   <tag>.script.txt   the human-editable session: press/release/wait/hold lines, plus analog movements
# t_ms is milliseconds from the moment the game process was seen, so a session lines up with a launch.

param(
  [string]$Tag = (Get-Date -Format 'yyyyMMdd-HHmmss'),
  [switch]$StartGame,
  [string]$OutDir = '',
  [int]$Hz = 60,
  [int]$Seconds = 0,
  [string]$WaitForProcess = 'bfbc',
  [int]$WaitSeconds = 600,
  [int]$StickDeadzone = 7849,
  [int]$TriggerThreshold = 12
)

$ErrorActionPreference = 'Stop'
$ws = Split-Path -Parent $PSScriptRoot
if ([string]::IsNullOrWhiteSpace($OutDir)) { $OutDir = Join-Path $ws 'out\input' }
New-Item -ItemType Directory -Force -Path $OutDir | Out-Null

if (-not ('GamepadRecorder' -as [type])) {
  Add-Type -TypeDefinition @'
using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.Globalization;
using System.IO;
using System.Runtime.InteropServices;
using System.Text;
using System.Threading;

public static class GamepadRecorder {
  [StructLayout(LayoutKind.Sequential)]
  public struct XINPUT_GAMEPAD {
    public ushort wButtons;
    public byte bLeftTrigger, bRightTrigger;
    public short sThumbLX, sThumbLY, sThumbRX, sThumbRY;
  }
  [StructLayout(LayoutKind.Sequential)]
  public struct XINPUT_STATE { public uint dwPacketNumber; public XINPUT_GAMEPAD gp; }

  [DllImport("xinput9_1_0.dll", EntryPoint = "XInputGetState")]
  private static extern uint XInputGetState(uint userIndex, out XINPUT_STATE state);

  // XINPUT_GAMEPAD button bits, in the order the guest's own XINPUT_CAPABILITIES reports them.
  private static readonly ushort[] Bits = {
    0x0001, 0x0002, 0x0004, 0x0008, 0x0010, 0x0020, 0x0040, 0x0080,
    0x0100, 0x0200, 0x0400, 0x1000, 0x2000, 0x4000, 0x8000
  };
  private static readonly string[] Names = {
    "DPAD_UP", "DPAD_DOWN", "DPAD_LEFT", "DPAD_RIGHT", "START", "BACK", "LEFT_STICK", "RIGHT_STICK",
    "LEFT_SHOULDER", "RIGHT_SHOULDER", "GUIDE", "A", "B", "X", "Y"
  };

  public static string Run(string outDir, string tag, int hz, int maxSeconds, string waitFor,
                           int waitSeconds, int stickDeadzone, int triggerThreshold) {
    Directory.CreateDirectory(outDir);
    string basePath = Path.Combine(outDir, tag);
    var csv = new StreamWriter(basePath + ".csv", false, new UTF8Encoding(false));
    var script = new StreamWriter(basePath + ".script.txt", false, new UTF8Encoding(false));
    csv.AutoFlush = true; script.AutoFlush = false;

    // Wait for the game so that t=0 is the moment the title starts, which is what a replay needs.
    if (!string.IsNullOrEmpty(waitFor)) {
      var deadline = Stopwatch.GetTimestamp() + (long)waitSeconds * Stopwatch.Frequency;
      while (Process.GetProcessesByName(waitFor).Length == 0) {
        if (Stopwatch.GetTimestamp() > deadline) { csv.Dispose(); script.Dispose(); return "TIMEOUT waiting for process " + waitFor; }
        Thread.Sleep(200);
      }
    }

    XINPUT_STATE prev = new XINPUT_STATE();
    bool havePrev = false;
    var pressedAt = new Dictionary<string, long>();
    var analogState = new Dictionary<string, int>();
    var sw = Stopwatch.StartNew();
    int intervalMs = Math.Max(1, 1000 / Math.Max(1, hz));
    int events = 0, samples = 0, notConnectedFor = 0;

    csv.WriteLine("t_ms,packet,buttons,lt,rt,lx,ly,rx,ry");
    script.WriteLine("# gamepad session " + tag + " recorded " + DateTime.Now.ToString("s"));
    script.WriteLine("# t = milliseconds from the start of the run; a hold is emitted as press, hold, release");
    script.WriteLine("# analog: stick <left|right> x,y and trigger <left|right> 0..255, only when they move");

    while (true) {
      long t = sw.ElapsedMilliseconds;
      if (maxSeconds > 0 && t > (long)maxSeconds * 1000) break;
      if (!string.IsNullOrEmpty(waitFor) && Process.GetProcessesByName(waitFor).Length == 0) break;

      XINPUT_STATE s;
      uint rc = XInputGetState(0, out s);
      if (rc != 0) {
        notConnectedFor += intervalMs;
        if (notConnectedFor > 5000) break;   // the pad vanished; stop rather than record silence
        Thread.Sleep(intervalMs);
        continue;
      }
      notConnectedFor = 0;
      if (havePrev && s.dwPacketNumber == prev.dwPacketNumber) { Thread.Sleep(intervalMs); continue; }

      samples++;
      var st = s.gp;
      csv.WriteLine(string.Format(CultureInfo.InvariantCulture, "{0},{1},0x{2:X4},{3},{4},{5},{6},{7},{8}",
        t, s.dwPacketNumber, st.wButtons, st.bLeftTrigger, st.bRightTrigger,
        st.sThumbLX, st.sThumbLY, st.sThumbRX, st.sThumbRY));

      for (int i = 0; i < Bits.Length; i++) {
        bool wasOn = havePrev && (prev.gp.wButtons & Bits[i]) != 0;
        bool on = (st.wButtons & Bits[i]) != 0;
        string name = Names[i];
        if (on && !wasOn) {
          pressedAt[name] = t;
          script.WriteLine("press " + name + "   # t=" + t);
          events++;
        } else if (!on && wasOn) {
          long at;
          if (pressedAt.TryGetValue(name, out at)) { script.WriteLine("hold " + name + " " + (t - at) + "   # t=" + t); pressedAt.Remove(name); }
          script.WriteLine("release " + name + "   # t=" + t);
          events++;
        }
      }

      RecordAnalog(script, analogState, "trigger left", havePrev ? prev.gp.bLeftTrigger : 0, st.bLeftTrigger, triggerThreshold, t, ref events);
      RecordAnalog(script, analogState, "trigger right", havePrev ? prev.gp.bRightTrigger : 0, st.bRightTrigger, triggerThreshold, t, ref events);
      RecordStick(script, analogState, "stick left", havePrev ? prev.gp.sThumbLX : 0, havePrev ? prev.gp.sThumbLY : 0,
                  st.sThumbLX, st.sThumbLY, stickDeadzone, t, ref events);
      RecordStick(script, analogState, "stick right", havePrev ? prev.gp.sThumbRX : 0, havePrev ? prev.gp.sThumbRY : 0,
                  st.sThumbRX, st.sThumbRY, stickDeadzone, t, ref events);

      prev = s;
      havePrev = true;
      Thread.Sleep(intervalMs);
    }

    // Anything still held down at the end gets an explicit release so a replay ends in a known state.
    foreach (KeyValuePair<string, long> kv in pressedAt) {
      script.WriteLine("hold " + kv.Key + " " + (sw.ElapsedMilliseconds - kv.Value) + "   # still held at end");
      script.WriteLine("release " + kv.Key + "   # t=" + sw.ElapsedMilliseconds);
    }
    script.WriteLine("# ended t=" + sw.ElapsedMilliseconds + " samples=" + samples + " events=" + events);
    script.Flush(); script.Dispose(); csv.Dispose();
    return "OK samples=" + samples + " events=" + events + " duration_ms=" + sw.ElapsedMilliseconds;
  }

  private static void RecordAnalog(StreamWriter script, Dictionary<string, int> state, string key,
                                  int before, int after, int threshold, long t, ref int events) {
    bool wasActive = state.ContainsKey(key);
    bool active = after >= threshold;
    if (!active && wasActive) { script.WriteLine("release " + key + "   # t=" + t); state.Remove(key); events++; }
    else if (active && !wasActive) { script.WriteLine("press " + key + "   # t=" + t); state[key] = after; events++; }
    else if (active && Math.Abs(after - before) >= 32) { script.WriteLine("value " + key + " " + after + "   # t=" + t); state[key] = after; events++; }
  }

  private static void RecordStick(StreamWriter script, Dictionary<string, int> state, string key,
                                 int bx, int by, int x, int y, int deadzone, long t, ref int events) {
    double before = Math.Sqrt((double)bx * bx + (double)by * by);
    double now = Math.Sqrt((double)x * x + (double)y * y);
    bool wasActive = state.ContainsKey(key);
    bool active = now >= deadzone;
    if (!active && wasActive) { script.WriteLine("release " + key + "   # t=" + t); state.Remove(key); events++; }
    else if (active) {
      string v = x.ToString(CultureInfo.InvariantCulture) + "," + y.ToString(CultureInfo.InvariantCulture);
      if (!wasActive) { script.WriteLine("stick " + key + " " + v + "   # t=" + t); state[key] = 0; events++; }
      else if (now - before >= (double)deadzone / 4.0) { script.WriteLine("stick " + key + " " + v + "   # t=" + t); events++; }
    }
  }
}
'@
}

Write-Host "recording into $OutDir\$Tag.(csv|script.txt) - play the game; this stops when bfbc exits"
if ($StartGame) {
  # -StartGame launches the title from here, through CreateProcess rather than the Windows shell - the shell is
  # where the "publisher could not be verified / Run" prompt lives, and a person clicking it would shift the
  # whole recording by an unknown amount. Their own pad is what is being recorded, so no input shim and the
  # default SDL backend. The timing anchor stays "the moment the game process appeared", which is now also
  # this moment, so the session lines up with the log line for line.
  $bin = Join-Path $ws 'project\bfbc\out\build\win-amd64-release'
  $argv = @('--title.game_root', (Join-Path $ws 'extracted'),
           '--app.user_root', (Join-Path $bin 'userdata'), '--app.cache_root', (Join-Path $bin 'cache'))
  $psi = New-Object System.Diagnostics.ProcessStartInfo
  $psi.FileName = (Join-Path $bin 'bfbc.exe')
  $psi.WorkingDirectory = $bin
  $psi.UseShellExecute = $false
  $psi.Arguments = (($argv | ForEach-Object { if ($_ -match '\s') { '"' + $_.Replace('"', '\"') + '"' } else { $_ } }) -join ' ')
  $game = [System.Diagnostics.Process]::Start($psi)
  Write-Output ("started bfbc pid=" + $game.Id + " - play with your pad, the recorder is listening")
}
$result = [GamepadRecorder]::Run($OutDir, $Tag, $Hz, $Seconds, $WaitForProcess, $WaitSeconds, $StickDeadzone, $TriggerThreshold)
Write-Host "recorder: $result"
$script = Join-Path $OutDir "$Tag.script.txt"
if (Test-Path $script) {
  Write-Host "--- event summary ---"
  Get-Content $script | Where-Object { $_ -match '^(press|release) ' } | ForEach-Object { ($_ -split '\s+')[1] } | Group-Object | Sort-Object Count -Descending | ForEach-Object { "  {0,3} x {1}" -f $_.Count, $_.Name }
  Write-Host ("script: " + $script)
}
