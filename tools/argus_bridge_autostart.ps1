# Register the logon task that runs the Argus MCP bridge (argus_mcp_http.py) in the background.
# No administrator rights are needed. Run it again after moving the project folder.
#
#   powershell -ExecutionPolicy Bypass -File tools\argus_bridge_autostart.ps1 -Start   register (or update) the task and start it now
#   powershell -ExecutionPolicy Bypass -File tools\argus_bridge_autostart.ps1          register (or update) the task only
#   powershell -ExecutionPolicy Bypass -File tools\argus_bridge_autostart.ps1 -Remove   remove the task
#
# The task starts about 20 seconds after you sign in to Windows. If registering the task is
# refused on this computer, a launcher is put into the Startup folder instead (same effect).
param([switch]$Start, [switch]$Remove)

$ErrorActionPreference = 'Stop'
$tools = Split-Path -Parent $MyInvocation.MyCommand.Path
$root = Split-Path -Parent $tools
$script = Join-Path $tools 'argus_mcp_http.py'
$pythonw = Join-Path (Split-Path -Parent (Get-Command python -ErrorAction Stop).Source) 'pythonw.exe'
if (-not (Test-Path -LiteralPath $pythonw)) { throw "pythonw.exe not found next to python.exe: $pythonw" }
$name = 'ArgusMcpBridge'
$user = [Security.Principal.WindowsIdentity]::GetCurrent().Name

if ($Remove) {
    if (Get-ScheduledTask -TaskName $name -ErrorAction SilentlyContinue) {
        Unregister-ScheduledTask -TaskName $name -Confirm:$false
        Write-Output "Removed the task $name."
    } else {
        Write-Output "The task $name is not installed."
    }
    return
}

try {
    $action = New-ScheduledTaskAction -Execute $pythonw -Argument ('"{0}"' -f $script) -WorkingDirectory $root
    $trigger = New-ScheduledTaskTrigger -AtLogOn -User $user
    $trigger.Delay = 'PT20S'
    $principal = New-ScheduledTaskPrincipal -UserId $user -LogonType Interactive -RunLevel Limited
    $settings = New-ScheduledTaskSettingsSet -AllowStartIfOnBatteries -DontStopIfGoingOnBatteries `
        -ExecutionTimeLimit ([TimeSpan]::Zero) -RestartCount 999 -RestartInterval (New-TimeSpan -Minutes 1) `
        -MultipleInstances IgnoreNew -StartWhenAvailable
    Register-ScheduledTask -TaskName $name -Action $action -Trigger $trigger -Principal $principal `
        -Settings $settings -Description 'Argus MCP to HTTP bridge (tools/argus_mcp_http.py)' -Force | Out-Null
    Write-Output "Registered the task $name. It starts after $user signs in."
    if ($Start) {
        Start-ScheduledTask -TaskName $name
        Write-Output 'Started the task.'
    }
} catch {
    Write-Output "Could not register the scheduled task ($($_.Exception.Message)). Using the Startup folder instead."
    $vbs = Join-Path $env:APPDATA 'Microsoft\Windows\Start Menu\Programs\Startup\ArgusMcpBridge.vbs'
    $content = 'Set sh = CreateObject("WScript.Shell")',
               ('sh.Run """{0}"" ""{1}""", 0, False' -f $pythonw, $script)
    Set-Content -LiteralPath $vbs -Value $content -Encoding ASCII
    Write-Output "Created $vbs"
    if ($Start) {
        Start-Process -FilePath $pythonw -ArgumentList ('"{0}"' -f $script) -WorkingDirectory $root
        Write-Output 'Started the bridge.'
    }
}
