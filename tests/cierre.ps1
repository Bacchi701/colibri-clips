# Abre y cierra Colibrí varias veces, como con «Salir», y comprueba que siempre
# termina bien. Con algo en movimiento, para que el cierre pille a la tarjeta
# gráfica a medio comprimir: su controlador trabaja en hilos propios.
param([Parameter(Mandatory)][string]$Exe, [int]$Veces = 5, [double]$Segundos = 2)
$ErrorActionPreference = 'Stop'
Add-Type -AssemblyName System.Windows.Forms
Add-Type -Namespace W -Name C -MemberDefinition @'
[DllImport("user32.dll", CharSet = CharSet.Unicode)] public static extern IntPtr FindWindow(string c, IntPtr t);
[DllImport("user32.dll")] public static extern bool PostMessage(IntPtr w, uint m, IntPtr a, IntPtr b);
'@
$form = New-Object System.Windows.Forms.Form -Property @{ Width = 640; Height = 360; TopMost = $true; Text = 'prueba' }
$box = New-Object System.Windows.Forms.Panel -Property @{ Width = 80; Height = 80; BackColor = 'Red' }
$form.Controls.Add($box); $form.Show()
function Mover([double]$s) {  # hasta que pasen $s segundos o termine el programa
    $sw = [Diagnostics.Stopwatch]::StartNew()
    while ($sw.Elapsed.TotalSeconds -lt $s -and -not $p.HasExited) {
        $box.Left = ($box.Left + 5) % 540
        [System.Windows.Forms.Application]::DoEvents(); Start-Sleep -Milliseconds 10
    }
}
$fallos = 0
for ($i = 1; $i -le $Veces; $i++) {
    $p = Start-Process -PassThru (Resolve-Path $Exe)
    $null = $p.Handle  # sin esto PowerShell no conserva el código de salida
    Mover $Segundos
    [void][W.C]::PostMessage([W.C]::FindWindow('ColibriClips', [IntPtr]::Zero), 0x10, [IntPtr]::Zero, [IntPtr]::Zero)  # WM_CLOSE
    Mover 10
    if (-not $p.HasExited) { Stop-Process $p; "${i}: no se cierra"; $fallos++ }
    elseif ($p.ExitCode) { "${i}: termina con el código {0:X8}" -f $p.ExitCode; $fallos++ }
}
$form.Close()
if ($fallos) { throw "Fallaron $fallos de $Veces cierres" }
"$Veces cierres sin fallos"
