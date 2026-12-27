# Abre Colibrí, deja que grabe, pulsa la tecla y comprueba que aparece el clip.
param([string]$Exe, [int]$Seconds = 10)
$ErrorActionPreference = 'Stop'
Add-Type -AssemblyName System.Windows.Forms, System.Drawing
Add-Type -Namespace W -Name U -MemberDefinition '[DllImport("user32.dll")] public static extern void keybd_event(byte k, byte s, uint f, UIntPtr e);'

$data = Join-Path $env:LOCALAPPDATA 'Colibri'
New-Item -ItemType Directory -Force $data, smoke | Out-Null
"[Colibri]`r`nSegundos=$Seconds`r`n" | Set-Content -Encoding Unicode (Join-Path $data 'colibri.ini')
$clips = Join-Path ([Environment]::GetFolderPath('MyVideos')) 'clips Colibri'

$p = Start-Process -PassThru (Resolve-Path $Exe)
# Algo que se mueva en pantalla, como haría un juego.
$form = New-Object System.Windows.Forms.Form -Property @{ Width = 640; Height = 360; TopMost = $true; Text = 'prueba' }
$box = New-Object System.Windows.Forms.Panel -Property @{ Width = 80; Height = 80; BackColor = 'Red' }
$form.Controls.Add($box); $form.Show()
$sw = [Diagnostics.Stopwatch]::StartNew(); $pressed = $false; $cpu = $null
while ($sw.Elapsed.TotalSeconds -lt $Seconds + 10) {
    $box.Left = [int]($sw.ElapsedMilliseconds / 5) % 540
    [System.Windows.Forms.Application]::DoEvents(); Start-Sleep -Milliseconds 15
    if (-not $cpu -and $sw.Elapsed.TotalSeconds -gt 3) { $p.Refresh(); $cpu = $p.TotalProcessorTime; $t0 = $sw.Elapsed }
    if (-not $pressed -and $sw.Elapsed.TotalSeconds -gt $Seconds + 5) {
        $p.Refresh()
        $used = ($p.TotalProcessorTime - $cpu).TotalSeconds / ($sw.Elapsed - $t0).TotalSeconds * 100
        "CPU: {0:N1} % de un núcleo; RAM privada: {1:N0} MB; hilos: {2}" -f $used, ($p.PrivateMemorySize64 / 1MB), $p.Threads.Count
        [W.U]::keybd_event(0x77, 0, 0, [UIntPtr]::Zero); [W.U]::keybd_event(0x77, 0, 2, [UIntPtr]::Zero)
        $pressed = $true
    }
}
if ($env:CI) {  # nunca se captura la pantalla de un equipo personal
    $b = [System.Windows.Forms.SystemInformation]::VirtualScreen
    $bmp = New-Object System.Drawing.Bitmap $b.Width, $b.Height
    [System.Drawing.Graphics]::FromImage($bmp).CopyFromScreen($b.Location, [System.Drawing.Point]::Empty, $b.Size)
    $bmp.Save((Join-Path (Resolve-Path smoke) 'pantalla.png'))
}
$form.Close()
if ($p.HasExited) { throw "Colibrí se cerró con código $($p.ExitCode)" }
Stop-Process $p
$clip = Get-ChildItem "$clips\*.mp4" -ErrorAction SilentlyContinue
if (-not $clip) { throw 'No se guardó ningún clip' }
$clip | ForEach-Object { "{0}: {1:N0} KB" -f $_.Name, ($_.Length / 1KB); Copy-Item $_ smoke }
