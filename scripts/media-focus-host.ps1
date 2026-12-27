[CmdletBinding(DefaultParameterSetName='Register')]
param (
    [Parameter(Mandatory,ParameterSetName='Register')]
    [ValidatePattern('^[a-p]{32}$')][string]$ExtensionId,
    [Parameter(ParameterSetName='Register')]
    [string]$HostPath,
    [Parameter(Mandatory,ParameterSetName='Remove')][switch]$Unregister
)
$ErrorActionPreference='Stop'
$name = 'com.custommedia.videoplayer'
$key = "HKCU:\Software\Google\Chrome\NativeMessagingHosts\$name"
$folder = Join-Path $env:LOCALAPPDATA 'CustomMedia\VideoPlayer'
$file = Join-Path $folder "$name.json"
if (Test-Path -LiteralPath $key) {
    $existing = (Get-Item -LiteralPath $key).GetValue('')
    if ($existing -and $existing -ne $file) { throw 'A different registration already exists.' }
}
if ($Unregister) {
    if (Test-Path -LiteralPath $key) { Remove-Item -LiteralPath $key -ErrorAction Stop }
    if (Test-Path -LiteralPath $file) { Remove-Item -LiteralPath $file }
    return
}
if (-not $PSBoundParameters.ContainsKey('HostPath')) {
    # Resolve paths in the script body so Windows PowerShell has set PSScriptRoot.
    $adjacent = Join-Path $PSScriptRoot 'MediaFocusHost.exe'
    $build = Join-Path $PSScriptRoot '..\build\release\MediaFocusHost.exe'
    if (Test-Path -LiteralPath $adjacent -PathType Leaf) {
        $HostPath = $adjacent
    } elseif ((Test-Path -LiteralPath (Join-Path $PSScriptRoot '..\CMakeLists.txt') -PathType Leaf) -and
              (Test-Path -LiteralPath $build -PathType Leaf)) {
        $HostPath = $build
    } else {
        $HostPath = Join-Path $env:ProgramFiles 'VideoPlayer\MediaFocusHost.exe'
    }
}
$exe = Get-Item -LiteralPath $HostPath
if ($exe.Name -ne 'MediaFocusHost.exe' -or $exe.PSIsContainer) { throw 'Expected MediaFocusHost.exe.' }
$null = New-Item -ItemType Directory -Path $folder -Force
$manifest = @{
    name=$name
    description='VideoPlayer playback focus'
    path=$exe.FullName
    type='stdio'
    allowed_origins=@("chrome-extension://$($ExtensionId.ToLowerInvariant())/")
} | ConvertTo-Json
[IO.File]::WriteAllText($file, $manifest, [Text.UTF8Encoding]::new($false))
$null = New-Item -Path $key -Force
Set-Item -LiteralPath $key -Value $file
