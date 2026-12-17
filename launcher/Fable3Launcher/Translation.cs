using System.IO;
using System.IO.Compression;
using System.Reflection;
using System.Security.Cryptography;
using System.Text;
using System.Text.Json;

namespace Fable3Launcher;

/// <summary>
/// The Brazilian Portuguese translation (translation\pt-br.json.gz, embedded as
/// payload/ptbr.json.gz). It holds only the translated strings, keyed by string
/// id: the game's text files are rebuilt on the player's PC from their own disc.
/// It goes into the English slot (data\language\en-uk\text\book.babel), so the game
/// shows it with its default language, and also into the Russian slot (with the
/// English fonts, which have every Portuguese accent), where launchers before 0.8.5
/// put it: players who switched the game to Russian for it still see Portuguese.
/// The originals are kept and put back when the translation is turned off.
/// </summary>
public static class Translation
{
    private const string Resource = "payload/ptbr.json.gz";

    /// <summary>Language slots that get the translation; the Russian one also gets the English fonts.</summary>
    private static readonly (string Lang, bool Fonts)[] Slots = { ("en-uk", false), ("ru-ru", true) };

    public static bool IsAvailable =>
        Assembly.GetExecutingAssembly().GetManifestResourceInfo(Resource) != null;

    private static string BookPath(GameLayout layout, string lang) =>
        Path.Combine(layout.GameDir, "data", "language", lang, "text", "book.babel");

    private static string Dir(GameLayout layout) => Path.Combine(layout.RecompDir, "translation");
    // Same backup names as the launchers before 0.8.5 for ru-ru (ru-ru_book.babel.original, ru-ru_fonts.original).
    private static string BackupPath(GameLayout layout, string lang) => Path.Combine(Dir(layout), $"{lang}_book.babel.original");
    private static string StampPath(GameLayout layout, string lang) => Path.Combine(Dir(layout), $"pt-br.{lang}.stamp");

    private static bool IsInstalled(GameLayout layout, string lang)
    {
        string book = BookPath(layout, lang);
        return File.Exists(book) && File.Exists(StampPath(layout, lang)) &&
               File.ReadAllText(StampPath(layout, lang)).Trim() == Stamp(book);
    }

    /// <summary>Whether the game's English text file is the translated one this launcher makes.</summary>
    public static bool IsInstalled(GameLayout layout) => IsInstalled(layout, "en-uk");

    /// <summary>Puts the game's text in the wanted state; a no-op when it already is.</summary>
    public static void Apply(GameLayout layout, bool enabled, Action<string>? say = null)
    {
        if (!IsAvailable) return;
        // 0.6.x stamp of the Russian slot: its backups are reused, the slot is rebuilt with the current data.
        string oldStamp = Path.Combine(Dir(layout), "pt-br.stamp");
        if (File.Exists(oldStamp))
        {
            if (!enabled && File.Exists(BackupPath(layout, "ru-ru")) && File.Exists(BookPath(layout, "ru-ru")))
                File.WriteAllText(StampPath(layout, "ru-ru"), Stamp(BookPath(layout, "ru-ru")));  // so it is restored below
            File.Delete(oldStamp);
        }
        foreach ((string lang, bool fonts) in Slots)
        {
            string book = BookPath(layout, lang);
            if (!File.Exists(book)) continue;
            bool installed = IsInstalled(layout, lang);
            if (enabled)
            {
                if (fonts) ApplyFonts(layout, true);
                // The stamp also holds the translation's hash, so a launcher with an
                // updated translation rebuilds the file.
                if (installed) continue;
                Directory.CreateDirectory(Dir(layout));
                string backup = BackupPath(layout, lang);
                if (!File.Exists(backup)) File.Copy(book, backup);
                string temp = book + ".new";
                int count = Build(backup, temp);
                File.Move(temp, book, overwrite: true);
                File.WriteAllText(StampPath(layout, lang), Stamp(book));
                say?.Invoke($"Brazilian Portuguese translation installed in {lang} ({count} strings).");
            }
            else if (installed || File.Exists(StampPath(layout, lang)))
            {
                if (fonts) ApplyFonts(layout, false);
                if (File.Exists(BackupPath(layout, lang))) File.Copy(BackupPath(layout, lang), book, overwrite: true);
                File.Delete(StampPath(layout, lang));
                say?.Invoke($"Brazilian Portuguese translation removed from {lang} (original text restored).");
            }
        }
    }

    private static readonly string[] FontFiles = { "gui_large.bft", "gui_normal.bft", "gui_small.bft" };

    /// <summary>
    /// The Russian fonts lack some Portuguese accented letters (e.g. the ê of "você"
    /// is dropped), so while the translation is on the ru-ru fonts are the en-uk ones.
    /// The Russian originals are kept and restored.
    /// </summary>
    private static void ApplyFonts(GameLayout layout, bool enabled)
    {
        string langDir = Path.Combine(layout.GameDir, "data", "language");
        string ru = Path.Combine(langDir, "ru-ru", "fonts");
        string en = Path.Combine(langDir, "en-uk", "fonts");
        string backupDir = Path.Combine(Dir(layout), "ru-ru_fonts.original");
        if (!Directory.Exists(ru)) return;
        foreach (string name in FontFiles)
        {
            string target = Path.Combine(ru, name);
            string backup = Path.Combine(backupDir, name);
            if (enabled)
            {
                string source = Path.Combine(en, name);
                if (!File.Exists(source) || !File.Exists(target)) continue;
                if (File.ReadAllBytes(source).AsSpan().SequenceEqual(File.ReadAllBytes(target))) continue;
                Directory.CreateDirectory(backupDir);
                if (!File.Exists(backup)) File.Copy(target, backup);
                File.Copy(source, target, overwrite: true);
            }
            else if (File.Exists(backup))
            {
                File.Copy(backup, target, overwrite: true);
            }
        }
    }

    private static string Stamp(string book)
    {
        string fileHash = Convert.ToHexString(SHA256.HashData(File.ReadAllBytes(book)))[..16];
        return $"{fileHash} {DataHash.Value}";
    }

    private static readonly Lazy<string> DataHash = new(() =>
    {
        using Stream stream = Assembly.GetExecutingAssembly().GetManifestResourceStream(Resource)!;
        return Convert.ToHexString(SHA256.HashData(stream))[..16];
    });

    /// <summary>Writes the translated book.babel built from the original; returns the strings replaced.</summary>
    private static int Build(string originalPath, string outPath)
    {
        using JsonDocument data = LoadData();
        JsonElement ids = data.RootElement.GetProperty("ids");
        JsonElement texts = data.RootElement.GetProperty("texts");
        var babel = Babel.Read(originalPath);
        var replaced = new Dictionary<uint, string>();
        for (int i = 0; i < babel.Entries.Length; i++)
        {
            uint id = babel.Entries[i].Id;
            if (!ids.TryGetProperty(id.ToString("X8"), out JsonElement key)) continue;
            string? text = texts[key.GetInt32()].GetString();
            if (text == null) continue;
            // Keep the original's trailing NULs (part of the record).
            string original = babel.RawText(i);
            int nulls = original.Length - original.TrimEnd('\0').Length;
            replaced[id] = text + new string('\0', nulls);
        }
        babel.Write(outPath, replaced);
        return replaced.Count;
    }

    private static JsonDocument LoadData()
    {
        using Stream stream = Assembly.GetExecutingAssembly().GetManifestResourceStream(Resource)
                              ?? throw new InvalidOperationException("This launcher has no translation.");
        using var gzip = new GZipStream(stream, CompressionMode.Decompress);
        return JsonDocument.Parse(gzip);
    }

    /// <summary>Test entry point: Fable3Launcher.exe --translation-build &lt;original&gt; &lt;out&gt;.</summary>
    public static int BuildForTest(string originalPath, string outPath) => Build(originalPath, outPath);

    /// <summary>
    /// Fable III's book.babel: big-endian header [magic, count], count entries of
    /// (id, block tag, offset), then zlib blocks of UTF-16BE records (length in
    /// chars, then the text), then a tail kept as is.
    /// </summary>
    private sealed class Babel
    {
        public readonly record struct Entry(uint Id, uint Tag, uint Offset);

        private byte[] _header = Array.Empty<byte>();
        public Entry[] Entries = Array.Empty<Entry>();
        private readonly List<(uint Tag, byte[] Data)> _blocks = new();
        private readonly Dictionary<uint, int> _blockByTag = new();
        private byte[] _tail = Array.Empty<byte>();

        private static uint U32(byte[] d, int p) =>
            (uint)(d[p] << 24 | d[p + 1] << 16 | d[p + 2] << 8 | d[p + 3]);

        private static void PutU32(Stream s, uint v)
        {
            s.WriteByte((byte)(v >> 24)); s.WriteByte((byte)(v >> 16));
            s.WriteByte((byte)(v >> 8)); s.WriteByte((byte)v);
        }

        public static Babel Read(string path)
        {
            byte[] d = File.ReadAllBytes(path);
            var b = new Babel { _header = d[..8] };
            int n = (int)U32(d, 4);
            b.Entries = new Entry[n];
            for (int i = 0; i < n; i++)
                b.Entries[i] = new Entry(U32(d, 8 + i * 12), U32(d, 12 + i * 12), U32(d, 16 + i * 12));
            int pos = 8 + n * 12;
            int blocks = (int)U32(d, pos);
            pos += 4;
            for (int i = 0; i < blocks; i++)
            {
                uint tag = U32(d, pos), csize = U32(d, pos + 4), usize = U32(d, pos + 8);
                pos += 12;
                using var z = new ZLibStream(new MemoryStream(d, pos, (int)csize), CompressionMode.Decompress);
                var raw = new MemoryStream((int)usize);
                z.CopyTo(raw);
                if (raw.Length != usize) throw new InvalidDataException("book.babel: bad block size.");
                b._blockByTag[tag] = b._blocks.Count;
                b._blocks.Add((tag, raw.ToArray()));
                pos += (int)csize;
            }
            b._tail = d[pos..];
            return b;
        }

        public string RawText(int i)
        {
            Entry e = Entries[i];
            byte[] block = _blocks[_blockByTag[e.Tag]].Data;
            int length = (int)U32(block, (int)e.Offset);
            return Encoding.BigEndianUnicode.GetString(block, (int)e.Offset + 4, length * 2);
        }

        /// <summary>Rewrites every block with the replaced texts; records that shared an offset stay shared.</summary>
        public void Write(string path, Dictionary<uint, string> replaced)
        {
            var byBlock = new Dictionary<uint, List<int>>();
            for (int i = 0; i < Entries.Length; i++)
            {
                if (!byBlock.TryGetValue(Entries[i].Tag, out var list)) byBlock[Entries[i].Tag] = list = new();
                list.Add(i);
            }
            var newEntries = new Entry[Entries.Length];
            var body = new MemoryStream();
            foreach ((uint tag, _) in _blocks)
            {
                var indices = byBlock.TryGetValue(tag, out var l) ? l.OrderBy(i => Entries[i].Offset).ToList() : new();
                var current = new MemoryStream();
                var seen = new Dictionary<(uint, string), uint>();
                foreach (int i in indices)
                {
                    Entry e = Entries[i];
                    string text = replaced.TryGetValue(e.Id, out string? t) ? t : RawText(i);
                    if (seen.TryGetValue((e.Offset, text), out uint shared))
                    {
                        newEntries[i] = e with { Offset = shared };
                        continue;
                    }
                    byte[] encoded = Encoding.BigEndianUnicode.GetBytes(text);
                    uint offset = (uint)current.Length;
                    seen[(e.Offset, text)] = offset;
                    newEntries[i] = e with { Offset = offset };
                    PutU32(current, (uint)(encoded.Length / 2));
                    current.Write(encoded);
                }
                var compressed = new MemoryStream();
                using (var z = new ZLibStream(compressed, CompressionLevel.SmallestSize, leaveOpen: true))
                    z.Write(current.GetBuffer(), 0, (int)current.Length);
                PutU32(body, tag);
                PutU32(body, (uint)compressed.Length);
                PutU32(body, (uint)current.Length);
                compressed.Position = 0;
                compressed.CopyTo(body);
            }
            using var file = File.Create(path);
            file.Write(_header);
            foreach (Entry e in newEntries)
            {
                PutU32(file, e.Id); PutU32(file, e.Tag); PutU32(file, e.Offset);
            }
            PutU32(file, (uint)_blocks.Count);
            body.Position = 0;
            body.CopyTo(file);
            file.Write(_tail);
        }
    }
}
