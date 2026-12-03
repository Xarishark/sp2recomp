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
using System.Threading;

namespace Sp2Recomp.Launcher {
    [DataContract] public sealed class CachedStageStamp {
        [DataMember] public string Spv, Metadata;
        [DataMember] public long SpvBytes, SpvTicks, MetadataBytes, MetadataTicks;
    }
    [DataContract] public sealed class PreparationReceipt {
        [DataMember] public int Version;
        [DataMember] public string Assets;
        [DataMember(EmitDefaultValue=false)] public string Compiler;
        [DataMember] public List<CachedStageStamp> Stages;
    }
    [DataContract] public sealed class QuickPreparationReceipt {
        [DataMember] public int Version,StageCount;
        [DataMember] public string Source;
        [DataMember(EmitDefaultValue=false)] public string Compiler;
        [DataMember] public long IndexBytes,IndexTicks;
    }
    public static class Preparation {
        static readonly Regex HashName = new Regex("^[0-9a-f]{16}$", RegexOptions.CultureInvariant);
        static readonly HashSet<string> Extensions = new HashSet<string>(new[]{".szs",".sarc",".pack",".bfres",".bfsha",".bnsh",".sharcb",".byml",".byaml",".esetb"}, StringComparer.OrdinalIgnoreCase);
        internal static bool ShaderAsset(string path){return Extensions.Contains(Path.GetExtension(path));}
        static string QuickPath(string cache){return Path.Combine(cache,"launcher-quick-v1.xml");}
        static PreparationReceipt Index(string cache,CancellationToken token) {
            token.ThrowIfCancellationRequested();string path=Path.Combine(cache,"launcher-preparation-v1.xml");
            if(!File.Exists(path)||new FileInfo(path).Length>(32L<<20))return null;
            Development.Plain(path);var index=Storage.Read<PreparationReceipt>(path);
            if(index==null||index.Version!=1||string.IsNullOrEmpty(index.Assets)||index.Stages==null||index.Stages.Count==0||index.Stages.Count>100000)return null;
            foreach(var entry in index.Stages) {
                token.ThrowIfCancellationRequested();
                if(entry==null||string.IsNullOrEmpty(entry.Spv)||entry.SpvBytes<20||entry.SpvBytes>(64L<<20)||entry.SpvBytes%4!=0||entry.SpvTicks<=0||entry.MetadataBytes<=0||entry.MetadataBytes>(32L<<20)||entry.MetadataTicks<=0)return null;
                var parts=entry.Spv.Split('/');string hash;
                if(parts.Length==1){hash=Path.GetFileNameWithoutExtension(parts[0]);if(entry.Metadata!="results.tsv")return null;}
                else if(parts.Length==3&&parts[0]=="runtime"){hash=parts[1];if(parts[2]!=hash+".spv"||entry.Metadata!="runtime/"+hash+"/results.tsv")return null;}
                else return null;
                if(!HashName.IsMatch(hash)||!entry.Spv.EndsWith(".spv",StringComparison.Ordinal))return null;
            }
            return index;
        }
        public static void InvalidateQuick(string cache,string compiler=null){Storage.Write(QuickPath(cache),new QuickPreparationReceipt{Version=0,Compiler=compiler});}
        public static void RecordQuick(string cache,string source,CancellationToken token,string compiler=null) {
            var index=Index(cache,token);if(index==null)throw new IOException("The shader completion index is missing or invalid. Run Verify / Repair shaders.");
            WriteQuick(cache,source,index.Stages.Count,compiler);
        }
        static void WriteQuick(string cache,string source,int count,string compiler=null) {
            var info=new FileInfo(Path.Combine(cache,"launcher-preparation-v1.xml"));
            Storage.Write(QuickPath(cache),new QuickPreparationReceipt{Version=1,Source=source,Compiler=compiler,StageCount=count,IndexBytes=info.Length,IndexTicks=info.LastWriteTimeUtc.Ticks});
        }
        public static bool CompilerChanged(string cache,string compiler) {
            try {
                string path=QuickPath(cache);
                if(File.Exists(path)) {
                    Development.Plain(path);if(new FileInfo(path).Length>65536)return false;
                    var marker=Storage.Read<QuickPreparationReceipt>(path);
                    if(marker!=null&&!string.IsNullOrEmpty(marker.Compiler))return marker.Compiler!=compiler;
                }
                var index=Index(cache,CancellationToken.None);
                return index!=null&&!string.IsNullOrEmpty(index.Compiler)&&index.Compiler!=compiler;
            }catch(Exception){return false;}
        }
        // Normal Play only reads a small marker and the index's file stamp.
        // Existing completed indexes are adopted once with a bounded XML/path
        // structure check, without opening every shader. The renderer retains
        // its per-use validation. A present invalid marker is never adopted.
        public static bool QuickCurrent(string cache,string source,CancellationToken token,string compiler=null) {
            try {
                token.ThrowIfCancellationRequested();string path=QuickPath(cache);
                if(!File.Exists(path)) {
                    var adopted=Index(cache,token);if(adopted==null)return false;
                    if(compiler!=null&&!string.IsNullOrEmpty(adopted.Compiler)&&adopted.Compiler!=compiler)return false;
                    WriteQuick(cache,source,adopted.Stages.Count,compiler);return true;
                }
                Development.Plain(path);if(new FileInfo(path).Length>65536)return false;
                var marker=Storage.Read<QuickPreparationReceipt>(path);
                if(marker==null||marker.Version!=1||marker.Source!=source||(compiler!=null&&marker.Compiler!=compiler)||marker.StageCount<1||marker.StageCount>100000)return false;
                string index=Path.Combine(cache,"launcher-preparation-v1.xml");Development.Plain(index);var info=new FileInfo(index);
                return info.Length==marker.IndexBytes&&info.LastWriteTimeUtc.Ticks==marker.IndexTicks;
            }catch(OperationCanceledException){throw;}catch(Exception){return false;}
        }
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
        // Enumerations provide file attributes, length and timestamps together.
        // Check cache ancestors once and each child for links; do not repeat a
        // whole ancestor walk and several separate stats for every cached file.
        sealed class CacheFiles {
            readonly string root,runtime;
            readonly CancellationToken token;
            readonly Dictionary<string,FileSystemInfo> top;
            Dictionary<string,FileSystemInfo> runtimeEntries,lastEntries;
            string lastDirectory;
            public CacheFiles(string cache,CancellationToken stop) {
                root=Path.GetFullPath(cache);runtime=Path.Combine(root,"runtime");token=stop;
                Development.Plain(root);top=ReadDirectory(root);
            }
            static void PlainEntry(FileSystemInfo info) {
                if((info.Attributes&FileAttributes.ReparsePoint)!=0)throw new IOException("Linked shader cache entries are not allowed.");
            }
            Dictionary<string,FileSystemInfo> ReadDirectory(string directory) {
                var entries=new Dictionary<string,FileSystemInfo>(StringComparer.OrdinalIgnoreCase);
                foreach(var info in new DirectoryInfo(directory).EnumerateFileSystemInfos()) {
                    token.ThrowIfCancellationRequested();entries.Add(info.Name,info);
                    if(entries.Count>200002)throw new IOException("Shader cache contains too many files.");
                }
                return entries;
            }
            Dictionary<string,FileSystemInfo> Runtime() {
                if(runtimeEntries!=null)return runtimeEntries;
                FileSystemInfo info;
                if(!top.TryGetValue("runtime",out info))return runtimeEntries=new Dictionary<string,FileSystemInfo>();
                PlainEntry(info);if(!(info is DirectoryInfo))throw new IOException("Invalid runtime shader cache.");
                return runtimeEntries=ReadDirectory(runtime);
            }
            public DirectoryInfo[] Stages() {
                var stages=new List<DirectoryInfo>();
                foreach(var info in Runtime().Values) {token.ThrowIfCancellationRequested();PlainEntry(info);if(info is DirectoryInfo&&HashName.IsMatch(info.Name))stages.Add((DirectoryInfo)info);}
                return stages.ToArray();
            }
            public FileInfo File(string relative) {
                token.ThrowIfCancellationRequested();
                string directory=Path.GetDirectoryName(relative.Replace('/',Path.DirectorySeparatorChar));
                Dictionary<string,FileSystemInfo> entries;
                if(string.IsNullOrEmpty(directory))entries=top;
                else {
                    string[] parts=directory.Split(Path.DirectorySeparatorChar);
                    if(parts.Length!=2||parts[0]!="runtime"||!HashName.IsMatch(parts[1]))throw new IOException("Invalid shader cache path.");
                    if(lastDirectory!=directory) {
                        FileSystemInfo stage;
                        if(!Runtime().TryGetValue(parts[1],out stage))return null;
                        PlainEntry(stage);if(!(stage is DirectoryInfo))return null;
                        lastEntries=ReadDirectory(stage.FullName);lastDirectory=directory;
                    }
                    entries=lastEntries;
                }
                FileSystemInfo file;if(!entries.TryGetValue(Path.GetFileName(relative),out file))return null;
                PlainEntry(file);return file as FileInfo;
            }
        }
        static bool Spirv(FileInfo info,long expected) {
            if(info==null||expected<20||expected>(64L<<20)||expected%4!=0||info.Length!=expected)return false;
            using(var stream=System.IO.File.OpenRead(info.FullName))using(var reader=new BinaryReader(stream))return reader.ReadUInt32()==0x07230203;
        }
        static IEnumerable<CachedStageStamp> Entries(CacheFiles files,string metadata,bool runtime,string requiredHash,CancellationToken token) {
            var meta=files.File(metadata);if(meta==null)yield break;
            if(meta.Length>(32L<<20))throw new IOException("Shader metadata is too large.");
            using(var reader=new StreamReader(meta.FullName,Encoding.UTF8,true)) {
                string header=reader.ReadLine();if(header==null)yield break;
                string[] columns=header.Split('\t');int hash=Array.IndexOf(columns,"hash"),status=Array.IndexOf(columns,"status"),bytes=Array.IndexOf(columns,"spv_bytes");
                if(hash<0||status<0||bytes<0)yield break;
                string line;
                while((line=reader.ReadLine())!=null) {
                    token.ThrowIfCancellationRequested();string[] row=line.Split('\t');long size;
                    if(row.Length!=columns.Length||!HashName.IsMatch(row[hash])||(requiredHash!=null&&requiredHash!=row[hash])||(row[status]!="ok"&&row[status]!="ok-retry")||!long.TryParse(row[bytes],NumberStyles.None,CultureInfo.InvariantCulture,out size))continue;
                    string relative=(runtime?"runtime/"+row[hash]+"/":"")+row[hash]+".spv";var spv=files.File(relative);
                    if(!Spirv(spv,size))continue;
                    yield return new CachedStageStamp {Spv=relative,Metadata=metadata,SpvBytes=size,SpvTicks=spv.LastWriteTimeUtc.Ticks,MetadataBytes=meta.Length,MetadataTicks=meta.LastWriteTimeUtc.Ticks};
                }
            }
        }
        public static void RecordComplete(string directory,string assetsBefore) {RecordCache(Path.Combine(directory,"private/spirv"),assetsBefore,Fingerprint(directory));}
        public static void RecordCache(string cache,string assetsBefore,string assetsAfter) {RecordCache(cache,assetsBefore,assetsAfter,null,CancellationToken.None);}
        public static void RecordCache(string cache,string assetsBefore,string assetsAfter,Action<long,long> progress,CancellationToken token,string compiler=null) {
            token.ThrowIfCancellationRequested();
            if(assetsAfter!=assetsBefore)throw new IOException("Game assets changed during preparation. Try again before starting the game.");
            var files=new CacheFiles(cache,token);
            var stages=new List<CachedStageStamp>(Entries(files,"results.tsv",false,null,token));
            var directories=files.Stages();long checkedCount=0;
            if(progress!=null)progress(0,directories.Length);
            foreach(var child in directories) {
                token.ThrowIfCancellationRequested();stages.AddRange(Entries(files,"runtime/"+child.Name+"/results.tsv",true,child.Name,token));
                ++checkedCount;if(progress!=null&&(checkedCount%64==0||checkedCount==directories.Length))progress(checkedCount,directories.Length);
                if(stages.Count>100000)throw new IOException("Shader cache has too many stages.");
            }
            token.ThrowIfCancellationRequested();
            if(stages.Count==0||stages.Count>100000)throw new IOException("Preparation completed without a usable shader cache.");
            Storage.Write(Path.Combine(cache,"launcher-preparation-v1.xml"),new PreparationReceipt{Version=1,Assets=assetsBefore,Compiler=compiler,Stages=stages});
        }
        public static bool Current(string directory) {
            try{return System.IO.File.Exists(ReceiptPath(directory))&&CurrentCache(Path.Combine(directory,"private/spirv"),Fingerprint(directory));}catch(Exception){return false;}
        }
        public static bool CurrentCache(string cache,string assets) {return CurrentCache(cache,assets,null,CancellationToken.None);}
        public static bool CurrentCache(string cache,string assets,Action<long,long> progress,CancellationToken token) {
            try {
                token.ThrowIfCancellationRequested();string path=Path.Combine(cache,"launcher-preparation-v1.xml");
                if(!System.IO.File.Exists(path)||new FileInfo(path).Length>(32L<<20))return false;
                Development.Plain(path);var receipt=Storage.Read<PreparationReceipt>(path);
                if(receipt==null||receipt.Version!=1||receipt.Stages==null||receipt.Stages.Count==0||receipt.Stages.Count>100000||receipt.Assets!=assets)return false;
                var files=new CacheFiles(cache,token);var checkedMetadata=new HashSet<string>(StringComparer.OrdinalIgnoreCase);long checkedCount=0;
                if(progress!=null)progress(0,receipt.Stages.Count);
                foreach(var entry in receipt.Stages) {
                    token.ThrowIfCancellationRequested();
                    if(entry==null||string.IsNullOrEmpty(entry.Spv))return false;
                    string[] parts=entry.Spv.Split('/');string hash;
                    if(parts.Length==1){hash=Path.GetFileNameWithoutExtension(parts[0]);if(entry.Metadata!="results.tsv")return false;}
                    else if(parts.Length==3&&parts[0]=="runtime"){hash=parts[1];if(parts[2]!=hash+".spv"||entry.Metadata!="runtime/"+hash+"/results.tsv")return false;}
                    else return false;
                    if(!HashName.IsMatch(hash)||!entry.Spv.EndsWith(".spv",StringComparison.Ordinal))return false;
                    var spv=files.File(entry.Spv);
                    if(!Spirv(spv,entry.SpvBytes)||spv.LastWriteTimeUtc.Ticks!=entry.SpvTicks)return false;
                    if(checkedMetadata.Add(entry.Metadata)) {
                        var metadata=files.File(entry.Metadata);
                        if(metadata==null||metadata.Length!=entry.MetadataBytes||metadata.LastWriteTimeUtc.Ticks!=entry.MetadataTicks)return false;
                    }
                    ++checkedCount;if(progress!=null&&(checkedCount%64==0||checkedCount==receipt.Stages.Count))progress(checkedCount,receipt.Stages.Count);
                }
                return true;
            }catch(OperationCanceledException){throw;}catch(Exception){return false;}
        }
    }

    public static class PortablePreparation {
        static string CompilerFingerprint(ProcessStartInfo start) {
            string tools=start.EnvironmentVariables["NX_SHADER_COMPILER_ROOT"];
            Development.Plain(tools);
            var text=new StringBuilder(ShaderCompatibility.Identity+"\n");
            foreach(string path in Directory.GetFiles(tools).OrderBy(p=>p,StringComparer.Ordinal)) {
                Development.Plain(path);var info=new FileInfo(path);
                text.Append(Path.GetFileName(path)).Append('|').Append(info.Length).Append('|').Append(info.LastWriteTimeUtc.Ticks).Append('\n');
            }
            using(var hash=SHA256.Create())return BitConverter.ToString(hash.ComputeHash(Encoding.UTF8.GetBytes(text.ToString()))).Replace("-","");
        }
        static void PreserveIncompatibleCache(string cache) {
            Development.Plain(cache);
            string parent=Path.Combine(Path.GetDirectoryName(cache),"shader-history");
            Directory.CreateDirectory(parent);Development.Plain(parent);
            // Same-volume rename of exactly the shader cache; no player content is moved.
            Directory.Move(cache,Path.Combine(parent,"incompatible-"+Guid.NewGuid().ToString("N")));
            Directory.CreateDirectory(cache);
        }
        static string QuickFingerprint(ProcessStartInfo start,string manifest) {
            string data=start.EnvironmentVariables["RECOMPLAUNCHER_DATA"],content=start.EnvironmentVariables["NX_DATA_ROOT"],tools=start.EnvironmentVariables["NX_SHADER_COMPILER_ROOT"];
            Development.Plain(content);Development.Plain(tools);Development.Plain(start.FileName);
            var text=new StringBuilder("sp2-portable-quick-v2\n"+Development.Build+"\n"+ShaderCompatibility.Identity+"\n"+content+"\n");
            text.Append(Development.Hash(Path.Combine(data,"ready.xml"))).Append('|').Append(Development.Hash(manifest)).Append('\n');
            foreach(string path in Directory.GetFiles(tools).OrderBy(p=>p,StringComparer.Ordinal)) {
                Development.Plain(path);var info=new FileInfo(path);
                text.Append(Path.GetFileName(path)).Append('|').Append(info.Length).Append('|').Append(info.LastWriteTimeUtc.Ticks).Append('\n');
            }
            using(var hash=SHA256.Create())return BitConverter.ToString(hash.ComputeHash(Encoding.UTF8.GetBytes(text.ToString()))).Replace("-","");
        }
        static string Fingerprint(ProcessStartInfo start,string manifest) {
            string content=start.EnvironmentVariables["NX_DATA_ROOT"],tools=start.EnvironmentVariables["NX_SHADER_COMPILER_ROOT"];
            Development.Plain(content);Development.Plain(tools);Development.Plain(start.FileName);
            var text=new StringBuilder("sp2-v552-portable-preparation-v2\n"+Development.Build+"\n"+ShaderCompatibility.Identity+"\n");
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
        public static int Ensure(ProcessStartInfo start,string manifest,Action<string> report,LaunchProgress launch,bool forcePreparation=false,bool repair=false) {
            var token=launch.Token;token.ThrowIfCancellationRequested();
            string data=start.EnvironmentVariables["RECOMPLAUNCHER_DATA"],cache=Path.Combine(data,"cache","spirv");
            launch.Update("Checking preparation record","Checking the installation and saved shader index...");
            string quick=QuickFingerprint(start,manifest);
            string compiler=CompilerFingerprint(start);
            if(!forcePreparation&&Preparation.QuickCurrent(cache,quick,token,compiler)){report("Shader preparation record is current. Full verification is available under Verify / Repair shaders.");return 0;}
            if(Preparation.CompilerChanged(cache,compiler)) {
                token.ThrowIfCancellationRequested();
                launch.Update("Updating shader compatibility","Preserving the previous compiler's cache before preparing compatible shaders...");
                PreserveIncompatibleCache(cache);repair=true;
            }
            Preparation.InvalidateQuick(cache,compiler);
            launch.Update("Scanning game assets","Checking game and installed Octo shader assets...");
            string before=Fingerprint(start,manifest);token.ThrowIfCancellationRequested();
            launch.Update("Checking saved shaders","Reading the existing shader cache index...");
            string arguments=start.Arguments,logPath=start.EnvironmentVariables["NX_LOG"];
            string oldProgress=start.EnvironmentVariables["NX_SHADER_PREPARATION_PROGRESS"],oldCancel=start.EnvironmentVariables["NX_SHADER_PREPARATION_CANCEL"];
            string oldVerify=start.EnvironmentVariables["NX_SHADER_VERIFY"];
            string cancel=Path.Combine(data,"cache","cancel-shader-preparation-"+Guid.NewGuid().ToString("N"));
            start.Arguments="--compile-shaders-only";
            start.EnvironmentVariables["NX_LOG"]=Path.Combine(data,"logs","shader-preparation.log");
            start.EnvironmentVariables["NX_SHADER_PREPARATION_PROGRESS"]="1";
            start.EnvironmentVariables["NX_SHADER_PREPARATION_CANCEL"]=cancel;
            if(repair)start.EnvironmentVariables["NX_SHADER_VERIFY"]="1";else start.EnvironmentVariables.Remove("NX_SHADER_VERIFY");
            try {
                token.ThrowIfCancellationRequested();launch.Update("Preparing shaders","Checking the compiler and existing shader cache...");
                report("Preparing shaders before starting the game...");int code;
                using(var process=Process.Start(start)) {
                    process.OutputDataReceived+=delegate(object s,DataReceivedEventArgs e){if(e.Data!=null&&!launch.NativeLine(e.Data))Console.WriteLine(e.Data);};
                    process.ErrorDataReceived+=delegate(object s,DataReceivedEventArgs e){if(e.Data!=null)Console.Error.WriteLine(e.Data);};
                    process.BeginOutputReadLine();process.BeginErrorReadLine();Stopwatch canceledFor=null;
                    while(!process.WaitForExit(100))if(token.IsCancellationRequested) {
                        if(canceledFor==null) {
                            canceledFor=Stopwatch.StartNew();
                            try{using(var flag=new FileStream(cancel,FileMode.CreateNew,FileAccess.Write)){}}
                            catch(IOException){try{process.Kill();}catch(InvalidOperationException){}}
                            catch(UnauthorizedAccessException){try{process.Kill();}catch(InvalidOperationException){}}
                        }
                        if(canceledFor.ElapsedMilliseconds>10000)try{process.Kill();}catch(InvalidOperationException){}
                    }
                    process.WaitForExit();code=process.ExitCode;
                }
                token.ThrowIfCancellationRequested();
                if(code==0) {
                    launch.Update("Verifying shader cache","Checking completed shader files before saving the cache index...");
                    Preparation.RecordCache(cache,before,Fingerprint(start,manifest),(done,total)=>launch.Update("Verifying shader cache",done==total?"Saving the verified shader cache index...":"Checking completed shader files...",done,total),token,compiler);
                    if(QuickFingerprint(start,manifest)!=quick)throw new IOException("The installation changed during preparation. Try again.");
                    Preparation.RecordQuick(cache,quick,token,compiler);
                }
                else if(code==2)report("Some shaders could not be prepared. First-use compilation remains enabled; preparation will retry next time.");
                else throw new IOException(code==3?"Shader preparation canceled. The game was not started.":"Shader preparation failed (exit "+code+"). The game was not started; see shader-preparation.log.");
                return code;
            }finally {
                start.Arguments=arguments;start.EnvironmentVariables["NX_LOG"]=logPath;
                if(oldProgress==null)start.EnvironmentVariables.Remove("NX_SHADER_PREPARATION_PROGRESS");else start.EnvironmentVariables["NX_SHADER_PREPARATION_PROGRESS"]=oldProgress;
                if(oldCancel==null)start.EnvironmentVariables.Remove("NX_SHADER_PREPARATION_CANCEL");else start.EnvironmentVariables["NX_SHADER_PREPARATION_CANCEL"]=oldCancel;
                if(oldVerify==null)start.EnvironmentVariables.Remove("NX_SHADER_VERIFY");else start.EnvironmentVariables["NX_SHADER_VERIFY"]=oldVerify;
                if(System.IO.File.Exists(cancel))System.IO.File.Delete(cancel);
            }
        }
    }
}
