using System.IO;
using System.Text;

namespace Fable3Launcher;

/// <summary>One file inside an Xbox 360 disc image.</summary>
public sealed record XisoFile(string Path, long Offset, long Size);

/// <summary>
/// Reads the game partition (XDVDFS / "XISO") of an Xbox 360 disc image.
///
/// Layout: 2048-byte sectors. The volume descriptor sits at sector 32 of the
/// game partition and starts with "MICROSOFT*XBOX*MEDIA", followed by the root
/// directory's sector and size (little-endian). A directory is a binary tree of
/// entries: u16 left / u16 right (child offsets in 4-byte units, 0 = none,
/// 0xFFFF = empty slot), u32 sector, u32 size, u8 attributes (0x10 = directory),
/// u8 name length, name.
/// </summary>
public sealed class XisoReader : IDisposable
{
    private const int SectorSize = 2048;
    private static readonly byte[] Magic = Encoding.ASCII.GetBytes("MICROSOFT*XBOX*MEDIA");

    // Game partition offsets: plain XISO, XGD2, XGD3, XGD1.
    private static readonly long[] PartitionOffsets = { 0, 0xFD90000, 0x2080000, 0x18300000 };

    private readonly FileStream _stream;
    private readonly long _base;

    public XisoReader(string isoPath)
    {
        _stream = new FileStream(isoPath, FileMode.Open, FileAccess.Read, FileShare.Read,
                                 1 << 20, FileOptions.SequentialScan);
        foreach (long offset in PartitionOffsets)
        {
            if (offset + 0x10000 + SectorSize > _stream.Length) continue;
            byte[] header = ReadAt(offset + 0x10000, Magic.Length);
            if (header.AsSpan().SequenceEqual(Magic))
            {
                _base = offset;
                return;
            }
        }
        _stream.Dispose();
        throw new InvalidDataException("This file is not an Xbox 360 disc image (no XDVDFS game partition found).");
    }

    public List<XisoFile> ListFiles()
    {
        byte[] volume = ReadAt(_base + 0x10000, 28);
        uint rootSector = BitConverter.ToUInt32(volume, 20);
        uint rootSize = BitConverter.ToUInt32(volume, 24);
        var files = new List<XisoFile>();
        ReadDirectory(rootSector, rootSize, "", files, 0);
        return files;
    }

    private void ReadDirectory(uint sector, uint size, string prefix, List<XisoFile> files, int depth)
    {
        if (size == 0) return;
        if (depth > 64) throw new InvalidDataException("Directory tree is too deep; the image may be damaged.");
        byte[] buffer = ReadAt(_base + (long)sector * SectorSize, (int)size);
        var visited = new HashSet<int>();
        void Node(int offset)
        {
            if (offset + 14 > buffer.Length || !visited.Add(offset)) return;
            ushort left = BitConverter.ToUInt16(buffer, offset);
            if (left == 0xFFFF) return;
            ushort right = BitConverter.ToUInt16(buffer, offset + 2);
            uint entrySector = BitConverter.ToUInt32(buffer, offset + 4);
            uint entrySize = BitConverter.ToUInt32(buffer, offset + 8);
            byte attributes = buffer[offset + 12];
            int nameLength = buffer[offset + 13];
            if (offset + 14 + nameLength > buffer.Length) return;
            string name = Encoding.Latin1.GetString(buffer, offset + 14, nameLength);
            if (left != 0) Node(left * 4);
            string path = prefix.Length == 0 ? name : prefix + "\\" + name;
            if ((attributes & 0x10) != 0)
                ReadDirectory(entrySector, entrySize, path, files, depth + 1);
            else
                files.Add(new XisoFile(path, _base + (long)entrySector * SectorSize, entrySize));
            if (right != 0) Node(right * 4);
        }
        Node(0);
    }

    /// <summary>Copies one file out of the image, reporting bytes as they are written.</summary>
    public void Extract(XisoFile file, string destination, Action<long> onBytes, CancellationToken cancel)
    {
        Directory.CreateDirectory(System.IO.Path.GetDirectoryName(destination)!);
        using var output = new FileStream(destination, FileMode.Create, FileAccess.Write, FileShare.None, 1 << 20);
        byte[] chunk = new byte[4 << 20];
        long remaining = file.Size;
        long position = file.Offset;
        while (remaining > 0)
        {
            cancel.ThrowIfCancellationRequested();
            int want = (int)Math.Min(chunk.Length, remaining);
            _stream.Position = position;
            _stream.ReadExactly(chunk, 0, want);
            output.Write(chunk, 0, want);
            position += want;
            remaining -= want;
            onBytes(want);
        }
    }

    private byte[] ReadAt(long offset, int count)
    {
        var data = new byte[count];
        _stream.Position = offset;
        _stream.ReadExactly(data, 0, count);
        return data;
    }

    public void Dispose() => _stream.Dispose();
}
