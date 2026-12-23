[CmdletBinding(DefaultParameterSetName = 'Install')]
param(
    [Parameter(ParameterSetName = 'Status', Mandatory)]
    [switch]$Status,
    [Parameter(ParameterSetName = 'Uninstall', Mandatory)]
    [switch]$Uninstall,
    [Parameter(ParameterSetName = 'Migrate', Mandatory)]
    [switch]$Migrate,
    [Parameter(ParameterSetName = 'Install')]
    [Parameter(ParameterSetName = 'Migrate')]
    [Parameter(ParameterSetName = 'Status')]
    [string]$Endpoint,
    [string]$BuildDirectory,
    [switch]$Json
)

$ErrorActionPreference = 'Stop'
if (!$Status) {
    $identity = [Security.Principal.WindowsIdentity]::GetCurrent()
    $principal = [Security.Principal.WindowsPrincipal]::new($identity)
    if (!$principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {
        throw 'Run as administrator to install, migrate or uninstall WinPcmFork.'
    }
}

if (!$BuildDirectory) { $BuildDirectory = Join-Path $PSScriptRoot 'build\Release' }
$directory = (Resolve-Path -LiteralPath $BuildDirectory).ProviderPath
$setup = Join-Path $directory 'WinPcmForkSetup.exe'
if (!(Test-Path -LiteralPath $setup -PathType Leaf)) {
    throw "Missing $setup. Run build.cmd first."
}

$command = if ($Status) { 'status' }
           elseif ($Uninstall) { 'uninstall' }
           elseif ($Migrate) { 'migrate' }
           else { 'install' }
$arguments = @($command)
if ($Endpoint) { $arguments += @('--endpoint', $Endpoint) }
if (!$Status -and !$Uninstall) { $arguments += @('--source', $directory) }
if ($Json) { $arguments += '--json' }
& $setup @arguments
exit $LASTEXITCODE
