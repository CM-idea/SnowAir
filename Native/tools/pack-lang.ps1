# Build-time lossless packer for the embedded zh-CN / en-US language JSON.
# The plaintext files in Src\Res stay as the editable source of truth.
# Output: <json>.xpress = "SLZ1" + uint32 original size + XPRESS-compressed UTF-8 JSON.
$ErrorActionPreference = 'Stop'

$res = Join-Path (Split-Path -Parent $PSScriptRoot) 'Src\Res'
$rc = Join-Path $res 'Resource.rc'

if (-not ('SnowAirLangPack' -as [type])) {
    # MSBuild sets LIB for cl.exe; it can name an optional atlmfc directory that is not
    # installed, which the CodeDom C# compiler used by Add-Type rejects. Hide it while
    # compiling this tiny P/Invoke helper.
    $savedLib = $env:LIB
    $savedLibPath = $env:LIBPATH
    try {
        $env:LIB = $null
        $env:LIBPATH = $null
        Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;

public static class SnowAirLangPack
{
    [DllImport("ntdll.dll")]
    private static extern uint RtlGetCompressionWorkSpaceSize(ushort format, out uint compress, out uint fragment);

    [DllImport("ntdll.dll")]
    private static extern uint RtlCompressBuffer(
        ushort format, byte[] input, uint inputSize,
        byte[] output, uint outputSize, uint chunkSize,
        out uint finalSize, IntPtr workspace);

    public static byte[] Compress(byte[] input)
    {
        const ushort format = 3; // COMPRESSION_FORMAT_XPRESS, same format consumed by RtlDecompressBuffer.
        uint cw, fw;
        uint status = RtlGetCompressionWorkSpaceSize(format, out cw, out fw);
        if (status != 0) throw new Exception("RtlGetCompressionWorkSpaceSize failed: 0x" + status.ToString("X8"));
        IntPtr workspace = Marshal.AllocHGlobal((int)Math.Max(cw, 1));
        try
        {
            byte[] output = new byte[input.Length + (input.Length / 8) + 4096];
            uint finalSize;
            status = RtlCompressBuffer(format, input, (uint)input.Length,
                output, (uint)output.Length, 4096, out finalSize, workspace);
            if (status != 0) throw new Exception("RtlCompressBuffer failed: 0x" + status.ToString("X8"));
            byte[] result = new byte[finalSize];
            Buffer.BlockCopy(output, 0, result, 0, (int)finalSize);
            return result;
        }
        finally
        {
            Marshal.FreeHGlobal(workspace);
        }
    }
}
'@
    }
    finally {
        $env:LIB = $savedLib
        $env:LIBPATH = $savedLibPath
    }
}

function Write-PackIfChanged([string]$jsonPath) {
    $raw = [IO.File]::ReadAllBytes($jsonPath)
    $packed = [SnowAirLangPack]::Compress($raw)
    $blob = New-Object byte[] (8 + $packed.Length)
    [BitConverter]::GetBytes([uint32]0x315A4C53).CopyTo($blob, 0) # "SLZ1" little-endian
    [BitConverter]::GetBytes([uint32]$raw.Length).CopyTo($blob, 4)
    [Buffer]::BlockCopy($packed, 0, $blob, 8, $packed.Length)

    $outPath = $jsonPath + '.xpress'
    $changed = $true
    if (Test-Path -LiteralPath $outPath) {
        $old = [IO.File]::ReadAllBytes($outPath)
        if ($old.Length -eq $blob.Length) {
            $changed = $false
            for ($i = 0; $i -lt $old.Length; $i++) {
                if ($old[$i] -ne $blob[$i]) { $changed = $true; break }
            }
        }
    }
    if ($changed) {
        [IO.File]::WriteAllBytes($outPath, $blob)
        Write-Host ("[lang-pack] {0}: {1} -> {2} bytes ({3} saved)" -f `
            [IO.Path]::GetFileName($outPath), $raw.Length, $blob.Length, ($raw.Length - $blob.Length))
    }
    return $changed
}

$anyChanged = $false
foreach ($jsonName in 'lang.zh-CN.json', 'lang.en-US.json') {
    $jsonPath = Join-Path $res $jsonName
    if (-not (Test-Path -LiteralPath $jsonPath)) { throw "Missing language source: $jsonPath" }
    if (Write-PackIfChanged $jsonPath) { $anyChanged = $true }
}

# MSBuild does not list RCDATA payload files as ResourceCompile inputs.
# Touch the .rc (not its contents) only when the generated packs changed, so RC re-runs.
if ($anyChanged) {
    (Get-Item -LiteralPath $rc).LastWriteTime = [DateTime]::Now
}
