// SPDX-License-Identifier: GPL-2.0-only
// External XvdTool.Streaming integration; not linked to the BSD runtime.
using System;
using System.Collections.Generic;
using System.IO;
using System.Linq;
using DiscUtils;
using DiscUtils.Ntfs;
using DiscUtils.Partitions;
using LibXboxOne;

namespace XvdTool.Streaming;

// Application-level contract, not a driver ABI. Providers own the lifetime of
// the virtual disk and must keep the source read-only throughout the callback.
internal interface ISystemOsDiskProvider
{
    string Id { get; }
    bool Supports(XvdHeader header);
    void Read(FileStream original, XvdHeader header, string stage, Action<Stream> consume);
}

internal sealed class PlainSystemOsDiskProvider : ISystemOsDiskProvider
{
    public string Id => "libxboxone-plaintext";

    public bool Supports(XvdHeader header) =>
        (uint)header.ContentType == 2 && header.VolumeFlags.HasFlag(XvdVolumeFlags.EncryptionDisabled)
        && (header.Type == XvdType.Fixed || header.Type == XvdType.Dynamic);

    public void Read(FileStream original, XvdHeader header, string stage, Action<Stream> consume)
    {
        if (!Supports(header) || original.CanWrite)
            throw new InvalidDataException("Readable SystemOS input required.");
        // Upstream XvdFile requests read/write access. It only sees this private copy.
        var copy = Path.Combine(stage, "input.xvd");
        original.Position = 0;
        using (var target = File.Open(copy, FileMode.CreateNew, FileAccess.Write, FileShare.None))
            original.CopyTo(target);
        using (var xvd = new XvdFile(copy))
        {
            if (!xvd.Load() || !xvd.HashTreeValid || !xvd.DataHashTreeValid || !xvd.XvcDataHashValid)
                throw new InvalidDataException("XVD metadata/integrity validation failed.");
            if (header.Type == XvdType.Dynamic)
            {
                var blocks = XvdMath.BytesToBlocks(header.DriveSize);
                if (header.DynamicHeaderLength < blocks * sizeof(uint))
                    throw new InvalidDataException("Truncated SystemOS BAT.");
                for (ulong block = 0; block < blocks; block++)
                {
                    var page = xvd.ReadBat(block);
                    if (page != XvdFile.INVALID_SECTOR && page % XvdFile.PAGES_PER_BLOCK != 0)
                        throw new InvalidDataException("Invalid SystemOS BAT entry alignment.");
                }
            }
            using var disk = new XvdFilesystemStream(xvd);
            consume(disk);
        }
    }
}

internal static class SystemOsExtractor
{
    private static void NoLinks(string path)
    {
        if (path.Replace('\\', '/').Split('/').Contains(".."))
            throw new IOException("Parent traversal is not accepted.");
        for (var p = new FileInfo(Path.GetFullPath(path)) as System.IO.FileSystemInfo; p != null;
             p = p is DirectoryInfo d ? d.Parent : ((FileInfo)p).Directory)
            if (p.Exists && (p.Attributes & FileAttributes.ReparsePoint) != 0)
                throw new IOException("Linked source/output paths are not accepted.");
    }

    private static XvdHeader ReadHeader(Stream stream)
    {
        if (stream.Length < 0x3000) throw new InvalidDataException("Truncated XVD header.");
        stream.Position = 0;
        using var reader = new BinaryReader(stream, System.Text.Encoding.UTF8, leaveOpen: true);
        var header = reader.ReadStruct<XvdHeader>();
        if (new string(header.Magic) != "msft-xvd") throw new InvalidDataException("Invalid XVD magic.");
        if (header.FormatVersion != 3 || header.DriveSize == 0 || header.DriveSize > long.MaxValue
            || ((uint)header.VolumeFlags & ~0x1fu) != 0)
            throw new InvalidDataException("Unsupported XVD version, flags or disk size.");
        return header;
    }

    // Only compiled-in readers are eligible. Never load provider code from an image.
    private static readonly ISystemOsDiskProvider[] Providers = { new PlainSystemOsDiskProvider() };

    private static ISystemOsDiskProvider? SelectProvider(XvdHeader header) =>
        Providers.SingleOrDefault(provider => provider.Supports(header));

    public static int ProviderInfo(string path)
    {
        try
        {
            NoLinks(path);
            using var source = File.Open(path, FileMode.Open, FileAccess.Read, FileShare.Read);
            var header = ReadHeader(source);
            var provider = SelectProvider(header);
            source.Position = 0;
            var digest = Convert.ToHexString(System.Security.Cryptography.SHA256.HashData(source)).ToLowerInvariant();
            Console.WriteLine(System.Text.Json.JsonSerializer.Serialize(new
            {
                schema = 1, sha256 = digest, content_type = (uint)header.ContentType,
                encrypted = !header.VolumeFlags.HasFlag(XvdVolumeFlags.EncryptionDisabled),
                provider = provider?.Id, sector_bytes = (int)header.SectorSize,
                logical_bytes = header.DriveSize, disk_opened = false
            }));
            return 0;
        }
        catch (Exception e) when (e is IOException or InvalidDataException or UnauthorizedAccessException or ArgumentException)
        {
            Console.Error.WriteLine("Cannot inspect XVD provider: " + e.Message);
            return 2;
        }
    }

    public static bool Handles(string path)
    {
        if (path.StartsWith("http", StringComparison.OrdinalIgnoreCase)) return false;
        NoLinks(path);
        using var stream = File.Open(path, FileMode.Open, FileAccess.Read, FileShare.Read);
        return (uint)ReadHeader(stream).ContentType == 2;
    }

    private static string Destination(string root, string name)
    {
        var parts = name.Replace('\\', '/').Split('/', StringSplitOptions.RemoveEmptyEntries);
        if (parts.Length == 0 || parts.Any(p => p is "." or ".." || p.Contains(':')))
            throw new IOException("Unsafe guest file path.");
        var path = Path.GetFullPath(Path.Combine(root, Path.Combine(parts)));
        if (!path.StartsWith(root + Path.DirectorySeparatorChar, StringComparison.OrdinalIgnoreCase))
            throw new IOException("Guest file path escapes output.");
        return path;
    }

    private static void Collect(DiscDirectoryInfo directory, List<DiscFileInfo> files, int depth,
                                HashSet<string> directories)
    {
        if (depth > 128 || directories.Count >= 100000 || !directories.Add(directory.FullName))
            throw new IOException("Filesystem directory limit/cycle detected.");
        if ((directory.Attributes & FileAttributes.ReparsePoint) != 0)
            throw new IOException("Guest reparse directories are not followed.");
        foreach (var file in directory.GetFiles())
        {
            if (files.Count >= 100000 || (file.Attributes & FileAttributes.ReparsePoint) != 0)
                throw new IOException("Filesystem file limit/reparse file detected.");
            files.Add(file);
        }
        foreach (var child in directory.GetDirectories()) Collect(child, files, depth + 1, directories);
    }

    public static int Extract(string source, string output)
    {
        NoLinks(source);
        NoLinks(output);
        output = Path.GetFullPath(output);
        if (File.Exists(output) || Directory.Exists(output))
            throw new IOException("Output must not already exist; nothing is replaced.");
        using var original = File.Open(source, FileMode.Open, FileAccess.Read, FileShare.Read);
        var header = ReadHeader(original);
        if ((uint)header.ContentType != 2) throw new InvalidDataException("SystemOS XVD required.");
        var provider = SelectProvider(header);
        if (provider == null)
        {
            if (header.VolumeFlags.HasFlag(XvdVolumeFlags.EncryptionDisabled))
                throw new InvalidDataException("Unsupported SystemOS disk type.");
            Console.Error.WriteLine("SystemOS payload is encrypted; no authorized disk provider is available.");
            return 3;
        }
        var parent = Path.GetDirectoryName(output) ?? throw new IOException("Output parent required.");
        Directory.CreateDirectory(parent);
        var stage = Path.Combine(parent, ".systemos-extract-" + Guid.NewGuid().ToString("N"));
        Directory.CreateDirectory(stage);
        var fileRoot = Path.Combine(stage, "files");
        Directory.CreateDirectory(fileRoot);
        long bytes = 0;
        var count = 0;
        try
        {
            var consumed = false;
            provider.Read(original, header, stage, disk =>
            {
                if (consumed || !disk.CanRead || !disk.CanSeek || disk.Length != (long)header.DriveSize)
                    throw new InvalidDataException("Invalid logical SystemOS disk.");
                consumed = true;
                disk.Position = 0;
                var geometry = Geometry.FromCapacity(disk.Length, (int)header.SectorSize);
                PartitionTable table;
                try
                {
                    table = new GuidPartitionTable(disk, geometry);
                    if (table.Partitions.Count == 0) throw new InvalidDataException("Empty GPT.");
                }
                catch (InvalidDataException) { table = new BiosPartitionTable(disk, geometry); }
                catch (IOException) { table = new BiosPartitionTable(disk, geometry); }
                if (table.Partitions.Count == 0) throw new InvalidDataException("No disk partitions found.");
                var names = new HashSet<string>(StringComparer.OrdinalIgnoreCase);
                for (var partition = 0; partition < table.Partitions.Count; partition++)
                {
                    using var content = table.Partitions[partition].Open();
                    using var fs = new NtfsFileSystem(content);
                    var files = new List<DiscFileInfo>();
                    Collect(fs.Root, files, 0, new HashSet<string>(StringComparer.OrdinalIgnoreCase));
                    foreach (var file in files)
                    {
                        var relative = table.Partitions.Count == 1 ? file.FullName :
                            "partition-" + partition + "/" + file.FullName.TrimStart('\\', '/');
                        var path = Destination(fileRoot, relative);
                        if (!names.Add(path)) throw new IOException("Duplicate guest file destination.");
                        Directory.CreateDirectory(Path.GetDirectoryName(path)!);
                        using var input = file.OpenRead();
                        using var target = File.Open(path, FileMode.CreateNew, FileAccess.Write, FileShare.None);
                        input.CopyTo(target);
                        if (target.Length != file.Length) throw new IOException("Incomplete guest file extraction.");
                        bytes = checked(bytes + target.Length);
                        count++;
                    }
                }
            });
            if (!consumed) throw new InvalidDataException("Disk provider returned no volume.");
            Directory.Move(fileRoot, output);
            Console.WriteLine($"Extracted SystemOS files={count}; bytes={bytes}; source_read_only=true");
            return 0;
        }
        finally
        {
            // Only this invocation's checked, randomly named staging directory is owned.
            if (Path.GetFullPath(stage).StartsWith(parent + Path.DirectorySeparatorChar, StringComparison.OrdinalIgnoreCase)
                && Path.GetFileName(stage).StartsWith(".systemos-extract-", StringComparison.Ordinal))
                Directory.Delete(stage, recursive: true);
        }
    }
}
