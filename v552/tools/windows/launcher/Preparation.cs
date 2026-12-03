using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.Globalization;
using System.IO;
using System.Linq;
using System.Runtime.Serialization;
using System.Security.Cryptography;
using System.Text;
using System.Text.RegularExpressions;

namespace Sp2Recomp.Launcher {
    [DataContract] public sealed class CachedStageStamp {
        [DataMember] public string Spv, Metadata;
        [DataMember] public long SpvBytes, SpvTicks, MetadataBytes, MetadataTicks;
    }
    [DataContract] public sealed class PreparationReceipt {
        [DataMember] public int Version;
        [DataMember] public string Assets;
        [DataMember] public List<CachedStageStamp> Stages;
    }
    public static class Preparation {
        static readonly Regex HashName = new Regex("^[0-9a-f]{16}$", RegexOptions.CultureInvariant);
        static readonly HashSet<string> Extensions = new HashSet<string>(new[]{".szs",".sarc",".pack",".bfres",".bfsha",".bnsh",".sharcb",".byml",".byaml",".esetb"}, StringComparer.OrdinalIgnoreCase);
        internal static bool ShaderAsset(string path){return Extensions.Contains(Path.GetExtension(path));}
        public static string ReceiptPath(string directory) { return Path.Combine(directory,"private/spirv/launcher-preparation-v1.xml"); }
        public static string Fingerprint(string directory) {
            Development.Plain(directory); directory=Path.GetFullPath(directory);
            var roots = new List<string> { Path.Combine(directory,"private/extract/romfs") };
            string aoc = Path.Combine(directory,"private/aoc");
            if (Directory.Exists(aoc)) {
                Development.Plain(aoc);
                foreach (string child in Directory.EnumerateDirectories(aoc).OrderBy(p=>p,StringComparer.Ordinal)) {
                    Development.Plain(child); int index; string name=Path.GetFileName(child);
                    if (int.TryParse(name,NumberStyles.None,CultureInfo.InvariantCulture,out index) && index>=0 && name==index.ToString(CultureInfo.InvariantCulture) && Directory.Exists(Path.Combine(child,"romfs"))) roots.Add(Path.Combine(child,"romfs"));
                }
            }
            var text = new StringBuilder("sp2-v552-preparation-v1\n" + Development.Build + "\n");
            foreach (string path in roots.SelectMany(Development.Files).Where(p=>Extensions.Contains(Path.GetExtension(p))).OrderBy(p=>p,StringComparer.Ordinal)) {
                var info=new FileInfo(path);
                text.Append(path.Substring(Path.GetFullPath(directory).TrimEnd('\\').Length).Replace('\\','/')).Append('|').Append(info.Length).Append('|').Append(info.LastWriteTimeUtc.Ticks).Append('\n');
            }
            foreach (string relative in new[]{"modules.json","private/shader-compiler/bundle.json"}) {
                string path=Path.Combine(directory,relative); Development.Plain(path);
                text.Append(relative).Append('|').Append(Development.Hash(path)).Append('\n');
            }
            using(var hash=SHA256.Create()) return BitConverter.ToString(hash.ComputeHash(Encoding.UTF8.GetBytes(text.ToString()))).Replace("-","");
        }
        static bool Spirv(string path, long expected) {
            if (expected<20 || expected>(64L<<20) || expected%4!=0 || !File.Exists(path)) return false;
            Development.Plain(path);
            if(new FileInfo(path).Length!=expected)return false;
            using(var stream=File.OpenRead(path)) using(var reader=new BinaryReader(stream)) return reader.ReadUInt32()==0x07230203;
        }
        static IEnumerable<CachedStageStamp> Entries(string cache, string metadata, bool runtime, string requiredHash) {
            if(!File.Exists(metadata))yield break;
            Development.Plain(metadata); var meta=new FileInfo(metadata);
            if(meta.Length>(32L<<20))throw new IOException("Shader metadata is too large.");
            using(var reader=new StreamReader(metadata,Encoding.UTF8,true)) {
                string header=reader.ReadLine(); if(header==null)yield break;
                string[] columns=header.Split('\t'); int hash=Array.IndexOf(columns,"hash"),status=Array.IndexOf(columns,"status"),bytes=Array.IndexOf(columns,"spv_bytes");
                if(hash<0||status<0||bytes<0)yield break;
                string line;
                while((line=reader.ReadLine())!=null) {
                    string[] row=line.Split('\t'); long size;
                    if(row.Length!=columns.Length || !HashName.IsMatch(row[hash]) || (requiredHash!=null&&requiredHash!=row[hash]) || (row[status]!="ok"&&row[status]!="ok-retry") || !long.TryParse(row[bytes],NumberStyles.None,CultureInfo.InvariantCulture,out size))continue;
                    string relative=(runtime?"runtime/"+row[hash]+"/":"")+row[hash]+".spv", spv=Path.Combine(cache,relative);
                    if(!Spirv(spv,size))continue;
                    var info=new FileInfo(spv);
                    yield return new CachedStageStamp {Spv=relative,Metadata=runtime?"runtime/"+row[hash]+"/results.tsv":"results.tsv",SpvBytes=size,SpvTicks=info.LastWriteTimeUtc.Ticks,MetadataBytes=meta.Length,MetadataTicks=meta.LastWriteTimeUtc.Ticks};
                }
            }
        }
        public static void RecordComplete(string directory, string assetsBefore) {
            RecordCache(Path.Combine(directory,"private/spirv"),assetsBefore,Fingerprint(directory));
        }
        public static void RecordCache(string cache,string assetsBefore,string assetsAfter) {
            if(assetsAfter!=assetsBefore)throw new IOException("Game assets changed during preparation. Try again before starting the game.");
            Development.Plain(cache);
            var stages=new List<CachedStageStamp>(Entries(cache,Path.Combine(cache,"results.tsv"),false,null));
            string runtime=Path.Combine(cache,"runtime");
            if(Directory.Exists(runtime)) {
                Development.Plain(runtime);
                foreach(string child in Directory.EnumerateDirectories(runtime)) {
                    Development.Plain(child); string hash=Path.GetFileName(child);
                    if(HashName.IsMatch(hash))stages.AddRange(Entries(cache,Path.Combine(child,"results.tsv"),true,hash));
                }
            }
            if(stages.Count==0 || stages.Count>100000)throw new IOException("Preparation completed without a usable shader cache.");
            Storage.Write(Path.Combine(cache,"launcher-preparation-v1.xml"),new PreparationReceipt{Version=1,Assets=assetsBefore,Stages=stages});
        }
        public static bool Current(string directory) {
            try{return File.Exists(ReceiptPath(directory))&&CurrentCache(Path.Combine(directory,"private/spirv"),Fingerprint(directory));}catch(Exception){return false;}
        }
        public static bool CurrentCache(string cache,string assets) {
            try {
                string path=Path.Combine(cache,"launcher-preparation-v1.xml");
                if(!File.Exists(path) || new FileInfo(path).Length>(32L<<20))return false;
                Development.Plain(path); var receipt=Storage.Read<PreparationReceipt>(path);
                if(receipt==null||receipt.Version!=1||receipt.Stages==null||receipt.Stages.Count==0||receipt.Stages.Count>100000||receipt.Assets!=assets)return false;
                var checkedMetadata=new HashSet<string>(StringComparer.OrdinalIgnoreCase);
                foreach(var entry in receipt.Stages) {
                    if(entry==null||string.IsNullOrEmpty(entry.Spv))return false;
                    string[] parts=entry.Spv.Split('/'); string hash;
                    if(parts.Length==1) {hash=Path.GetFileNameWithoutExtension(parts[0]); if(entry.Metadata!="results.tsv")return false;}
                    else if(parts.Length==3&&parts[0]=="runtime") {hash=parts[1];if(parts[2]!=hash+".spv"||entry.Metadata!="runtime/"+hash+"/results.tsv")return false;}
                    else return false;
                    if(!HashName.IsMatch(hash)||!entry.Spv.EndsWith(".spv",StringComparison.Ordinal))return false;
                    string spv=Path.Combine(cache,entry.Spv);
                    if(!Spirv(spv,entry.SpvBytes)||new FileInfo(spv).LastWriteTimeUtc.Ticks!=entry.SpvTicks)return false;
                    if(checkedMetadata.Add(entry.Metadata)) {
                        string metadata=Path.Combine(cache,entry.Metadata); Development.Plain(metadata); var info=new FileInfo(metadata);
                        if(info.Length!=entry.MetadataBytes||info.LastWriteTimeUtc.Ticks!=entry.MetadataTicks)return false;
                    }
                }
                return true;
            } catch(Exception) { return false; }
        }
    }
    public static class PortablePreparation {
        static string Fingerprint(ProcessStartInfo start,string manifest) {
            string content=start.EnvironmentVariables["NX_DATA_ROOT"],tools=start.EnvironmentVariables["NX_SHADER_COMPILER_ROOT"];
            Development.Plain(content);Development.Plain(tools);Development.Plain(start.FileName);
            var text=new StringBuilder("sp2-v552-portable-preparation-v1\n"+Development.Build+"\n");
            var exe=new FileInfo(start.FileName);
            text.Append(exe.Length).Append('|').Append(exe.LastWriteTimeUtc.Ticks).Append('\n');
            text.Append(Development.Hash(manifest)).Append('\n');
            foreach(string file in Development.Files(tools).OrderBy(p=>p,StringComparer.Ordinal))
                text.Append(file.Substring(tools.Length)).Append('|').Append(Development.Hash(file)).Append('\n');
            var roots=new List<string>{Path.Combine(content,"extract","romfs")};
            string aoc=Path.Combine(content,"aoc");
            if(Directory.Exists(aoc))foreach(string child in Directory.GetDirectories(aoc).OrderBy(p=>p,StringComparer.Ordinal)) {
                int index;string name=Path.GetFileName(child);
                if(int.TryParse(name,NumberStyles.None,CultureInfo.InvariantCulture,out index)&&index>=0&&name==index.ToString(CultureInfo.InvariantCulture)&&Directory.Exists(Path.Combine(child,"romfs")))roots.Add(Path.Combine(child,"romfs"));
            }
            foreach(string file in roots.SelectMany(Development.Files).Where(Preparation.ShaderAsset).OrderBy(p=>p,StringComparer.Ordinal)) {
                var info=new FileInfo(file);text.Append(file.Substring(content.Length)).Append('|').Append(info.Length).Append('|').Append(info.LastWriteTimeUtc.Ticks).Append('\n');
            }
            using(var hash=SHA256.Create())return BitConverter.ToString(hash.ComputeHash(Encoding.UTF8.GetBytes(text.ToString()))).Replace("-","");
        }
        public static int Ensure(ProcessStartInfo start,string manifest,Action<string> report) {
            string data=start.EnvironmentVariables["RECOMPLAUNCHER_DATA"],cache=Path.Combine(data,"cache","spirv");
            string before=Fingerprint(start,manifest);
            if(Preparation.CurrentCache(cache,before)){report("Shader preparation is current.");return 0;}
            // Use precisely the game's portable data/compiler environment. Never
            // call the guest bootstrap until the compile-only process has exited.
            string arguments=start.Arguments,logPath=start.EnvironmentVariables["NX_LOG"];
            start.Arguments="--compile-shaders-only";
            start.EnvironmentVariables["NX_LOG"]=Path.Combine(data,"logs","shader-preparation.log");
            try {
                report("Preparing shaders before starting the game...");
                int code;
                using(var process=Process.Start(start)) {
                    process.OutputDataReceived+=delegate(object s,DataReceivedEventArgs e){if(e.Data!=null)Console.WriteLine(e.Data);};
                    process.ErrorDataReceived+=delegate(object s,DataReceivedEventArgs e){if(e.Data!=null)Console.Error.WriteLine(e.Data);};
                    process.BeginOutputReadLine();process.BeginErrorReadLine();process.WaitForExit();code=process.ExitCode;
                }
                if(code==0)Preparation.RecordCache(cache,before,Fingerprint(start,manifest));
                else if(code==2)report("Some shaders could not be prepared. First-use compilation remains enabled; preparation will retry next time.");
                else throw new IOException(code==3?"Shader preparation canceled. The game was not started.":"Shader preparation failed (exit "+code+"). The game was not started; see shader-preparation.log.");
                return code;
            } finally {start.Arguments=arguments;start.EnvironmentVariables["NX_LOG"]=logPath;}
        }
    }
}
