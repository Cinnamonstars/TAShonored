// Decompresses a UE3 package whose body is LZO-compressed (Dishonored's cooked
// packages are), so UELib can read it.
//
// Layout of a compressed UE3 package:
//   [summary]  always uncompressed; ends with CompressionFlags + a table of chunks
//   [chunks]   each chunk: header (tag, block size, sizes), then a list of
//              (compressed, uncompressed) block sizes, then the LZO blocks
// Each chunk records where its data belongs in the *uncompressed* file. We rebuild
// that file: a summary with the chunk table removed, then each chunk's data at its
// uncompressed offset.

using System.IO.Compression;
using System.Text;
using lzo.net;

static class Unpacker
{
    const uint PackageTag = 0x9E2A83C1;
    const uint CompressLzo = 0x2;

    record Chunk(int UncompressedOffset, int UncompressedSize, int CompressedOffset, int CompressedSize);

    /// Returns the path to read: the original if it isn't compressed, otherwise a decompressed copy.
    public static string EnsureUncompressed(string packagePath, string cacheDir)
    {
        byte[] file = File.ReadAllBytes(packagePath);
        var r = new BinaryReader(new MemoryStream(file));

        if (r.ReadUInt32() != PackageTag) throw new InvalidDataException("Not a UE3 package");
        ushort fileVersion = r.ReadUInt16();
        r.ReadUInt16();                         // licensee version
        r.ReadInt32();                          // total header size
        SkipFString(r);                         // folder name
        r.ReadUInt32();                         // package flags
        r.BaseStream.Seek(6 * 4, SeekOrigin.Current);  // name/export/import count+offset
        if (fileVersion >= 415) r.ReadInt32();         // depends offset
        if (fileVersion >= 623) r.BaseStream.Seek(3 * 4, SeekOrigin.Current);  // guid tables
        if (fileVersion >= 584) r.ReadInt32();         // thumbnail table offset
        r.BaseStream.Seek(16, SeekOrigin.Current);     // package GUID
        int generations = r.ReadInt32();
        r.BaseStream.Seek(generations * 12, SeekOrigin.Current);
        r.ReadInt32();                          // engine version
        r.ReadInt32();                          // cooker version

        long flagsPos = r.BaseStream.Position;
        uint compressionFlags = r.ReadUInt32();
        int chunkCount = r.ReadInt32();
        if (chunkCount == 0) return packagePath;  // nothing to do
        if (compressionFlags != CompressLzo)
            throw new NotSupportedException($"Compression flags 0x{compressionFlags:X} (only LZO is supported)");

        var chunks = new List<Chunk>();
        for (int i = 0; i < chunkCount; i++)
            chunks.Add(new Chunk(r.ReadInt32(), r.ReadInt32(), r.ReadInt32(), r.ReadInt32()));
        long afterTable = r.BaseStream.Position;

        int outSize = chunks.Max(c => c.UncompressedOffset + c.UncompressedSize);
        byte[] output = new byte[outSize];

        // Summary: everything up to the flags, then flags=0 and an empty chunk table,
        // then the remaining summary fields (shifted up; the gap left at the end is unused).
        int restOfSummary = chunks.Min(c => c.CompressedOffset) - (int)afterTable;
        Array.Copy(file, 0, output, 0, flagsPos);
        BitConverter.GetBytes(0u).CopyTo(output, flagsPos);
        BitConverter.GetBytes(0).CopyTo(output, flagsPos + 4);
        Array.Copy(file, afterTable, output, flagsPos + 8, restOfSummary);

        foreach (var chunk in chunks)
            DecompressChunk(file, chunk, output);

        Directory.CreateDirectory(cacheDir);
        string outPath = Path.Combine(cacheDir, Path.GetFileName(packagePath));
        File.WriteAllBytes(outPath, output);
        Console.WriteLine($"Unpacked {Path.GetFileName(packagePath)}: {chunkCount} chunk(s), {file.Length:N0} -> {outSize:N0} bytes");
        return outPath;
    }

    static void DecompressChunk(byte[] file, Chunk chunk, byte[] output)
    {
        var r = new BinaryReader(new MemoryStream(file, chunk.CompressedOffset, chunk.CompressedSize));
        if (r.ReadUInt32() != PackageTag) throw new InvalidDataException("Bad chunk tag");
        int blockSize = r.ReadInt32();
        r.ReadInt32();                          // total compressed size
        int totalUncompressed = r.ReadInt32();
        int blockCount = (totalUncompressed + blockSize - 1) / blockSize;

        var blocks = new (int Compressed, int Uncompressed)[blockCount];
        for (int i = 0; i < blockCount; i++) blocks[i] = (r.ReadInt32(), r.ReadInt32());

        int dataPos = chunk.CompressedOffset + (int)r.BaseStream.Position;
        int writePos = chunk.UncompressedOffset;
        foreach (var (compressed, uncompressed) in blocks)
        {
            using var lzo = new LzoStream(new MemoryStream(file, dataPos, compressed), CompressionMode.Decompress);
            int read = 0;
            while (read < uncompressed)
            {
                int n = lzo.Read(output, writePos + read, uncompressed - read);
                if (n == 0) throw new InvalidDataException("LZO block ended early");
                read += n;
            }
            dataPos += compressed;
            writePos += uncompressed;
        }
    }

    static void SkipFString(BinaryReader r)
    {
        int length = r.ReadInt32();
        // Positive length = ANSI bytes, negative = UTF-16 characters (both include the terminator).
        r.BaseStream.Seek(length >= 0 ? length : -length * 2, SeekOrigin.Current);
    }
}
