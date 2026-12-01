' XFlow dev launcher - console-free entry (desktop shortcut target).
' Idempotent: won't spawn a second app instance (the base app has no
' single-instance lock - double-clicking twice = two windows fighting for
' focus). If the app is already up, skip straight to the attach launcher.
' 1) spawn the app only if no XStreaming.exe process exists
' 2) attach-only launcher: node spawns the engine + injects the UI
' Output -> %TEMP%\xs-flow-launch.log. ASCII-only for wscript/GBK safety.
Option Explicit
Dim sh, fso, repo, app, cmd, wmi, procs, already
Set sh = CreateObject("WScript.Shell")
Set fso = CreateObject("Scripting.FileSystemObject")
repo = fso.GetParentFolderName(WScript.ScriptFullName)
app = sh.ExpandEnvironmentStrings("%XSTREAMING_APP%")
If app = "%XSTREAMING_APP%" Then app = ""   ' 未设置：只 attach，不拉起应用
already = False
Set wmi = GetObject("winmgmts:\\.\root\cimv2")
Set procs = wmi.ExecQuery("SELECT ProcessId FROM Win32_Process WHERE Name = 'XStreaming.exe'")
If procs.Count > 0 Then
  already = True
ElseIf app <> "" Then
  sh.Run """" & app & """ --remote-debugging-port=9222", 1, False
  WScript.Sleep 3500 ' app windows up (Electron main + page targets)
End If
cmd = "cmd /c cd /d """ & repo & """ && node app\launch.mjs" & _
      " --engine ""build\local\xstreaming-engine.exe""" & _
      " >> ""%TEMP%\xs-flow-launch.log"" 2>&1"
sh.Run cmd, 0, False
