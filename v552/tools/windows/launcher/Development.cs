using System;
using System.Collections.Generic;
using System.IO;
using System.Linq;
using System.Runtime.InteropServices;
using System.Runtime.Serialization;
using System.Runtime.Serialization.Json;
using System.Security.Cryptography;

namespace Sp2Recomp.Launcher {
    [DataContract] public sealed class ModuleImage {
        [DataMember(Name="build_id")] public string BuildId;
        [DataMember(Name="image_sha256")] public string ImageHash;
        [DataMember(Name="image_size")] public long ImageSize;
    }
    [DataContract] public sealed class ModuleManifest {
        [DataMember(Name="main")] public ModuleImage Main;
        [DataMember(Name="sdk")] public ModuleImage Sdk;
    }
    public static class Development {
        public const string Build = "592c7051a4e620563d0296096d8f0ac500000000000000000000000000000000";
        public const string DefaultDirectory = @"C:\sp2stage\sp2-v552-dev";
        [StructLayout(LayoutKind.Sequential)] struct MemoryStatus {
            public uint Length, Load;
            public ulong TotalPhysical, AvailablePhysical, TotalPage, AvailablePage, TotalVirtual, AvailableVirtual, AvailableExtended;
        }
        [DllImport("kernel32.dll", SetLastError=true)] static extern bool GlobalMemoryStatusEx(ref MemoryStatus status);
        public static ulong AvailableMemory() {
            var status = new MemoryStatus(); status.Length = (uint)Marshal.SizeOf(status);
            if (!GlobalMemoryStatusEx(ref status)) throw new IOException("Cannot check available system RAM.");
            return status.AvailablePhysical;
        }
        public static void RequireMemory(ulong available) {
            if (available < (5UL << 30)) throw new InvalidOperationException("Need at least 5 GB free RAM. Close other applications and try again.");
        }
        public static void Plain(string path) {
            if (string.IsNullOrWhiteSpace(path) || path.Split('\\','/').Contains("..")) throw new IOException("Parent traversal is not allowed.");
            string full = Path.GetFullPath(path);
            while (!string.IsNullOrEmpty(full)) {
                if ((File.GetAttributes(full) & FileAttributes.ReparsePoint) != 0) throw new IOException("Linked paths are not allowed: " + full);
                full = Path.GetDirectoryName(full);
            }
        }
        public static IEnumerable<string> Files(string directory) {
            Plain(directory);
            foreach (string entry in Directory.EnumerateFileSystemEntries(directory)) {
                Plain(entry);
                if (Directory.Exists(entry)) { foreach (string file in Files(entry)) yield return file; }
                else yield return entry;
            }
        }
        public static string Hash(string path) {
            using (var hash = SHA256.Create()) using (var stream = File.OpenRead(path))
                return BitConverter.ToString(hash.ComputeHash(stream)).Replace("-", "").ToLowerInvariant();
        }
        public static string Validate(Settings settings) {
            try {
                if (settings.MemoryGB != 8) return "The development build uses an 8 GB memory limit.";
                if (string.Equals(Path.GetFullPath(settings.GameDirectory).TrimEnd('\\'), @"C:\sp2stage\sp2win", StringComparison.OrdinalIgnoreCase)) return "Keep 1.0 files separate. Select the 5.5.2 folder.";
                Plain(settings.GameDirectory);
                Plain(Path.Combine(settings.GameDirectory, settings.Executable));
                foreach (string relative in new[]{"private", "private/analysis", "private/extract/romfs", "modules.json"}) Plain(Path.Combine(settings.GameDirectory, relative));
                if (Directory.Exists(Path.Combine(settings.GameDirectory,"private/user"))) Files(Path.Combine(settings.GameDirectory,"private/user")).Count();
                return null;
            } catch (Exception error) { return error.Message; }
        }
        public static void VerifyImages(Settings settings) {
            string problem = Game.Validate(settings);
            if (problem != null) throw new InvalidOperationException(problem);
            string manifestPath = Path.Combine(settings.GameDirectory,"modules.json");
            if (new FileInfo(manifestPath).Length > (1 << 20)) throw new IOException("Module manifest is too large.");
            ModuleManifest manifest;
            using (var stream = File.OpenRead(manifestPath)) manifest = (ModuleManifest)new DataContractJsonSerializer(typeof(ModuleManifest)).ReadObject(stream);
            if (manifest == null || manifest.Main == null || manifest.Main.BuildId != Build || manifest.Sdk == null) throw new IOException("Expected the USA 5.5.2 module manifest.");
            foreach (var entry in new[]{new {Name="main", Image=manifest.Main}, new {Name="sdk", Image=manifest.Sdk}}) {
                string path = Path.Combine(settings.GameDirectory,"private/analysis",entry.Name+".bin");
                Plain(path);
                if (entry.Image.ImageSize <= 0 || entry.Image.ImageSize > (512L << 20) || new FileInfo(path).Length != entry.Image.ImageSize || !string.Equals(Hash(path), entry.Image.ImageHash, StringComparison.OrdinalIgnoreCase))
                    throw new IOException("Analysis image checksum mismatch: " + entry.Name);
            }
        }
    }
}
