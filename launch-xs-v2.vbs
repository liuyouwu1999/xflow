' XFlow dev launcher - console-free entry (desktop shortcut target).
' Idempotent: won't spawn a second app instance (the base app has no
' single-instance lock - double-clicking twice = two windows fighting for
' focus). All spawn/attach decisions live in app\launch.mjs - this shim just
' hands it the app path (or nothing for attach-only when %XSTREAMING_APP% is
' unset). launch.mjs picks a verified dynamic debug port; it never uses a
' fixed one, so nothing is hard-coded here either.
' Output -> %TEMP%\xs-flow-launch.log. ASCII-only for wscript/GBK safety.
Option Explicit
Dim sh, fso, repo, app, cmd
Set sh = CreateObject("WScript.Shell")
Set fso = CreateObject("Scripting.FileSystemObject")
repo = fso.GetParentFolderName(WScript.ScriptFullName)
app = sh.ExpandEnvironmentStrings("%XSTREAMING_APP%")
If app = "%XSTREAMING_APP%" Then app = ""   ' 未设置：只 attach，不拉起应用
cmd = "cmd /c cd /d """ & repo & """ && node app\launch.mjs" & _
      " --engine ""build\local\xstreaming-engine.exe"""
If app <> "" Then cmd = cmd & " --app """ & app & """"
cmd = cmd & " >> ""%TEMP%\xs-flow-launch.log"" 2>&1"
sh.Run cmd, 0, False
