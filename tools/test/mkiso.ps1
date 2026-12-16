# mkiso.ps1 -dir <папка> -out <файл.iso> [-label NAME]: собрать ISO средствами Windows (IMAPI2)
param([string]$dir, [string]$out, [string]$label = 'DIMOBOX')
$fs = New-Object -ComObject IMAPI2FS.MsftFileSystemImage
$fs.FileSystemsToCreate = 3      # ISO9660 + Joliet
$fs.FreeMediaBlocks = 0
$fs.VolumeName = $label
$fs.Root.AddTree((Resolve-Path $dir).Path, $false)
$image = $fs.CreateResultImage().ImageStream
$type = @'
using System;
using System.IO;
using System.Runtime.InteropServices;
using System.Runtime.InteropServices.ComTypes;
public static class IsoOut
{
    public static void Save(object stream, string path)
    {
        var s = (IStream)stream;
        var buffer = new byte[1 << 20];
        var read = Marshal.AllocHGlobal(4);
        using (var f = File.Create(path))
        {
            for (;;)
            {
                s.Read(buffer, buffer.Length, read);
                int n = Marshal.ReadInt32(read);
                if (n == 0) break;
                f.Write(buffer, 0, n);
            }
        }
        Marshal.FreeHGlobal(read);
    }
}
'@
Add-Type -TypeDefinition $type
[IsoOut]::Save($image, $out)
Get-Item $out | Select-Object Name, Length
