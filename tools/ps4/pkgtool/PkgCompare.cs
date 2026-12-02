// ps3recomp - a verb for LibOrbisPkg's PkgTool (tools/ps4/build-pkgtool.sh adds it):
//
//   PkgTool pkg_compare <package.pkg> <list.txt>
//
// Reads every file out of a fake package and compares it, byte for byte, with
// the file on disk it was made from. Nothing is extracted, so a package of
// tens of gigabytes is checked without room for a second copy of it.
//
// list.txt: a line a file, "path inside the package<TAB>file on disk", UTF-8.
// A listed sce_sys file that PkgTool keeps as an entry of the package itself
// (icon0.png, param.sfo...) is compared with that entry. Files the package
// has that the list does not name are counted and the first few printed
// (PkgTool adds sce_sys/keystone). Exit status 0: every listed file is in
// the package with the bytes of its source.
using System;
using System.Collections.Generic;
using System.IO;
using System.IO.MemoryMappedFiles;
using System.Linq;
using System.Threading;
using System.Threading.Tasks;
using LibOrbisPkg.PFS;
using LibOrbisPkg.PKG;
using LibOrbisPkg.Util;

namespace PkgTool
{
  static class PkgCompare
  {
    public static int Run(string[] args)
    {
      if (args.Length != 3)
      {
        Console.Error.WriteLine("usage: pkg_compare <package.pkg> <list.txt>   (list: path inside the package<TAB>file on disk)");
        return 2;
      }
      var want = new Dictionary<string, string>(StringComparer.Ordinal);
      foreach (var line in File.ReadLines(args[2]))
      {
        var tab = line.IndexOf('\t');
        if (tab > 0) want[line.Substring(0, tab)] = line.Substring(tab + 1);
      }

      long same = 0, differ = 0, bytes = 0;
      var seen = new HashSet<string>(StringComparer.Ordinal);
      var extra = new List<string>();
      var bad = new List<string>();
      var gate = new object();

      using (var mmf = MemoryMappedFile.CreateFromFile(args[1], FileMode.Open, null, 0, MemoryMappedFileAccess.Read))
      {
        Pkg pkg;
        using (var s = mmf.CreateViewStream(0, 0, MemoryMappedFileAccess.Read))
        {
          pkg = new PkgReader(s).ReadPkg();
          // what the package keeps of sce_sys as entries of its own
          foreach (var meta in pkg.Metas.Metas)
          {
            if (!EntryNames.IdToName.TryGetValue(meta.id, out var name)) continue;
            var path = "sce_sys/" + name;
            if (!want.TryGetValue(path, out var source) || path == "sce_sys/param.sfo") continue;
            var inPackage = new byte[meta.DataSize];
            s.Position = meta.DataOffset;
            for (int have = 0, got; have < inPackage.Length && (got = s.Read(inPackage, have, inPackage.Length - have)) > 0; have += got) { }
            seen.Add(path);
            if (inPackage.AsSpan().SequenceEqual(File.ReadAllBytes(source))) same++;
            else { differ++; bad.Add(path + " (a package entry)"); }
          }
        }
        var ekpfs = pkg.GetEkpfs();
        using (var acc = mmf.CreateViewAccessor((long)pkg.Header.pfs_image_offset, (long)pkg.Header.pfs_image_size, MemoryMappedFileAccess.Read))
        {
          var outer = new PfsReader(acc, pkg.Header.pfs_flags, ekpfs);
          var inner = new PfsReader(new PFSCReader(outer.GetFile("pfs_image.dat").GetView()));
          Parallel.ForEach(
            inner.GetAllFiles(),
            new ParallelOptions { MaxDegreeOfParallelism = Math.Max(1, Math.Min(8, Environment.ProcessorCount)) },
            () => (new byte[0x100000], new byte[0x100000]),
            (f, _, bufs) =>
            {
              // "/uroot/<path>": the image's root folder is not part of a title's path
              var full = f.FullName.TrimStart('/');
              var path = full.StartsWith("uroot/") ? full.Substring(6) : full;
              if (!want.TryGetValue(path, out var source))
              {
                lock (gate) extra.Add(path);
                return bufs;
              }
              bool equal;
              using (var file = new FileStream(source, FileMode.Open, FileAccess.Read, FileShare.Read, 0x1000, FileOptions.SequentialScan))
              {
                equal = file.Length == f.size;
                var view = f.GetView();
                long pos = 0;
                while (equal && pos < f.size)
                {
                  var n = (int)Math.Min(f.size - pos, bufs.Item1.Length);
                  view.Read(pos, bufs.Item1, 0, n);
                  for (int have = 0, got; have < n && (got = file.Read(bufs.Item2, have, n - have)) > 0; have += got) { }
                  equal = bufs.Item1.AsSpan(0, n).SequenceEqual(bufs.Item2.AsSpan(0, n));
                  pos += n;
                }
              }
              lock (gate)
              {
                seen.Add(path);
                bytes += f.size;
                if (equal) same++;
                else { differ++; bad.Add(path); }
              }
              return bufs;
            },
            _ => { });
        }
      }

      var missing = want.Keys.Where(p => !seen.Contains(p) && p != "sce_sys/param.sfo").OrderBy(p => p, StringComparer.Ordinal).ToList();
      Console.WriteLine($"compared {same + differ} files, {bytes} bytes: {same} identical, {differ} differ, {missing.Count} missing, {extra.Count} not in the list");
      foreach (var p in bad.Take(20)) Console.WriteLine("differs: " + p);
      foreach (var p in missing.Take(20)) Console.WriteLine("missing: " + p);
      foreach (var p in extra.OrderBy(p => p, StringComparer.Ordinal).Take(20)) Console.WriteLine("not in the list: " + p);
      return differ == 0 && missing.Count == 0 ? 0 : 1;
    }
  }
}
