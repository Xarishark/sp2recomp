using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.Globalization;
using System.IO;
using System.Linq;
using System.Runtime.Serialization;
using System.Text;
using System.Text.RegularExpressions;
using System.Threading;

namespace Sp2Recomp.Launcher {
    [DataContract] public sealed class HactoolSettings {
        [DataMember] public string Tool = "";
        [DataMember] public string Keys = "";
        [DataMember] public string TitleKeys = "";
        [DataMember] public string BaseGame = "";
        [DataMember] public string Update = "";
        [DataMember] public string[] Dlc = new string[0];
        [DataMember] public string Output = "";
        public static readonly string PathName = Path.Combine(Storage.Root, "hactool.xml");
        public static HactoolSettings Load() {
            try { return Storage.Read<HactoolSettings>(PathName) ?? new HactoolSettings(); } catch { return new HactoolSettings(); }
        }
    }
    public sealed class NcaInfo {
        public string Path, ContentType, RightsId;
        public ulong TitleId;
    }
    public sealed class ArchiveEntry { public string Name; public long Offset, Size; }
    public sealed class TicketInfo {
        public string RightsId, EncryptedTitleKey;
        public bool Personalized;
    }
    public sealed class HactoolImport {
        public const ulong ApplicationId = 0x01003BC0000A0000UL;
        readonly object gate = new object();
        Process active;
        volatile bool canceled;
        readonly Action<string> progress;
        readonly Dictionary<string,string> titleKeys = new Dictionary<string,string>(StringComparer.OrdinalIgnoreCase);
        readonly Dictionary<string,string> ticketKeys = new Dictionary<string,string>(StringComparer.OrdinalIgnoreCase);
        readonly HashSet<string> personalizedTickets = new HashSet<string>(StringComparer.OrdinalIgnoreCase);
        HactoolSettings options;
        string result, work;
        StreamWriter log;
        public HactoolImport(Action<string> report) { progress = report ?? delegate {}; }
        public void Cancel() {
            canceled = true;
            lock(gate) { if(active != null) try { if(!active.HasExited)active.Kill(); } catch(InvalidOperationException) {} }
        }
        void Check() { if(canceled)throw new OperationCanceledException("Extraction canceled. Partial output was kept for inspection."); }
        public static string Redact(string text) {
            if(text == null)return "";
            text = Regex.Replace(text, @"(?i)(?<![0-9a-z])(?:0x)?[0-9a-f]{32,}(?![0-9a-z])", "[redacted]");
            if(Regex.IsMatch(text,@"(?i)(titlekey|title key|content key|key area|decrypted key)\s*[:=]"))return "[key details hidden]";
            return text.Length>1200 ? text.Substring(0,1200) : text;
        }
        void Report(string message) { Check(); progress(message); if(log!=null){log.WriteLine(message);log.Flush();} }
        static string FilePath(string path, string label, bool required) {
            if(string.IsNullOrWhiteSpace(path)) { if(required)throw new IOException("Choose " + label + ".");return ""; }
            string full=System.IO.Path.GetFullPath(path); Development.Plain(full);
            if(!File.Exists(full))throw new IOException(label + " was not found.");return full;
        }
        public static void Validate(HactoolSettings settings) {
            if(settings == null)throw new ArgumentNullException("settings");
            FilePath(settings.Tool,"hactool.exe",true);FilePath(settings.Keys,"prod.keys",true);
            if(System.IO.Path.GetFileName(settings.Tool).Equals("hactoolnet.exe",StringComparison.OrdinalIgnoreCase))throw new IOException("Choose native hactool.exe; hactoolnet uses a different command interface.");
            FilePath(settings.TitleKeys,"title.keys",false);
            var inputs=new[]{settings.BaseGame,settings.Update}.Concat(settings.Dlc??new string[0]).Where(p=>!string.IsNullOrWhiteSpace(p)).ToArray();
            if(inputs.Length==0)throw new IOException("Choose a base game, update, or DLC archive.");
            if(!string.IsNullOrWhiteSpace(settings.Update)&&string.IsNullOrWhiteSpace(settings.BaseGame))throw new IOException("Choose the base game as well so the update can be merged correctly.");
            foreach(string path in inputs) {
                string full=FilePath(path,"input archive",true),extension=System.IO.Path.GetExtension(full).ToLowerInvariant();
                if(!new[]{".nsp",".xci",".nca"}.Contains(extension))throw new IOException("Use NSP, XCI, or NCA files. Decompress NSZ/XCZ archives first.");
            }
            if(string.IsNullOrWhiteSpace(settings.Output)||!Directory.Exists(settings.Output))throw new IOException("Choose an existing output folder.");
            Development.Plain(settings.Output);
            long inputBytes=inputs.Sum(p=>new FileInfo(p).Length);
            string drive=System.IO.Path.GetPathRoot(System.IO.Path.GetFullPath(settings.Output));
            if(drive.Length==3) {
                var info=new DriveInfo(drive);
                if(info.IsReady && info.AvailableFreeSpace < checked(inputBytes*3+(1L<<30)))throw new IOException("Not enough free space. Choose a drive with at least " + Math.Ceiling((inputBytes*3+(1L<<30))/(double)(1L<<30)).ToString(CultureInfo.InvariantCulture)+" GiB free for extraction and temporary files.");
            }
        }
        public static void SafeName(string name) {
            if(string.IsNullOrEmpty(name)||name=="."||name==".."||name.IndexOfAny(System.IO.Path.GetInvalidFileNameChars())>=0||name.IndexOfAny(new[]{'/','\\',':'})>=0||name.TrimEnd(' ','.')!=name)
                throw new IOException("Archive contains an unsafe file name.");
            string stem=name.Split('.')[0];
            if(Regex.IsMatch(stem,@"^(CON|PRN|AUX|NUL|COM[1-9]|LPT[1-9])$",RegexOptions.IgnoreCase))throw new IOException("Archive contains a reserved Windows file name.");
        }
        public static List<ArchiveEntry> ContainerEntries(string path, long offset, bool hfs) {
            using(var stream=File.OpenRead(path))using(var reader=new BinaryReader(stream)) {
                if(offset<0||offset>stream.Length-16)throw new IOException("Archive header is truncated.");
                stream.Position=offset;
                if(Encoding.ASCII.GetString(reader.ReadBytes(4))!=(hfs?"HFS0":"PFS0"))throw new IOException("Input is not a supported archive.");
                uint count=reader.ReadUInt32(),strings=reader.ReadUInt32();reader.ReadUInt32();
                if(count==0||count>100000||strings>16*1024*1024)throw new IOException("Archive file table is invalid.");
                long data=checked(offset+16+(long)count*(hfs?64:24)+strings);
                if(data>stream.Length)throw new IOException("Archive file table is truncated.");
                var rows=new List<Tuple<ulong,ulong,uint>>();
                for(uint i=0;i<count;i++) {
                    ulong at=reader.ReadUInt64(),size=reader.ReadUInt64();uint name=reader.ReadUInt32();reader.ReadUInt32();
                    if(hfs)reader.ReadBytes(40);
                    if(at>(ulong)(stream.Length-data)||size>(ulong)(stream.Length-data)-(ulong)at||name>=strings)throw new IOException("Archive entry is out of bounds.");
                    rows.Add(Tuple.Create(at,size,name));
                }
                byte[] names=reader.ReadBytes((int)strings);var seen=new HashSet<string>(StringComparer.OrdinalIgnoreCase);var result=new List<ArchiveEntry>();
                foreach(var row in rows) {
                    int end=Array.IndexOf(names,(byte)0,(int)row.Item3);if(end<0)throw new IOException("Archive name is unterminated.");
                    string name=new UTF8Encoding(false,true).GetString(names,(int)row.Item3,end-(int)row.Item3);SafeName(name);
                    if(!seen.Add(name))throw new IOException("Archive contains duplicate file names.");
                    result.Add(new ArchiveEntry{Name=name,Offset=checked(data+(long)row.Item1),Size=(long)row.Item2});
                }
                return result;
            }
        }
        string Run(List<string> arguments, string phase) {
            Check();Report(phase);
            var info=new ProcessStartInfo(System.IO.Path.GetFullPath(options.Tool),string.Join(" ",arguments.Select(Game.Quote))) {
                WorkingDirectory=work,UseShellExecute=false,CreateNoWindow=true,RedirectStandardError=true,RedirectStandardOutput=true
            };
            var stdout=new StringBuilder();var tail=new Queue<string>();object outputLock=new object();
            using(var process=new Process {StartInfo=info}) {
                DataReceivedEventHandler receive=delegate(object sender,DataReceivedEventArgs e){
                    if(e.Data==null)return;
                    lock(outputLock) {
                        if(stdout.Length<256*1024)stdout.AppendLine(e.Data);
                        string safe=Redact(e.Data);tail.Enqueue(safe);while(tail.Count>10)tail.Dequeue();
                        if(log!=null)log.WriteLine(safe);
                    }
                };
                process.OutputDataReceived+=receive;process.ErrorDataReceived+=receive;
                lock(gate){Check();process.Start();active=process;}
                try {
                    process.BeginOutputReadLine();process.BeginErrorReadLine();
                    while(!process.WaitForExit(100))Check();process.WaitForExit();Check();
                    lock(outputLock) {
                        if(log!=null)log.Flush();
                        if(process.ExitCode!=0)throw new IOException(phase+" failed (exit "+process.ExitCode+"). "+string.Join(" ",tail));
                        return stdout.ToString();
                    }
                } finally { lock(gate){if(!process.HasExited)process.Kill();process.WaitForExit();active=null;} }
            }
        }
        List<string> Args(string type, bool extract) {
            return new List<string>{extract?"-x":"-i","-k",System.IO.Path.GetFullPath(options.Keys),"--disablekeywarns","--suppresskeys","-t",type};
        }
        List<string> NcaArgs(NcaInfo nca, bool extract) {
            var args=Args("nca",extract);
            if(!string.IsNullOrEmpty(nca.RightsId)&&nca.RightsId.Trim('0').Length!=0) {
                string key;
                if(!titleKeys.TryGetValue(nca.RightsId,out key)&&!ticketKeys.TryGetValue(nca.RightsId,out key)) {
                    if(personalizedTickets.Contains(nca.RightsId))throw new IOException("This content has a personalized ticket. Select title.keys exported from the console that owns it.");
                    throw new IOException("No usable bundled ticket or matching title key was found for this content. Select title.keys containing the selected game's, update's and DLC's keys.");
                }
                args.Add("--titlekey="+key);
            }
            return args;
        }
        public static NcaInfo ParseInfo(string path,string text) {
            var title=Regex.Match(text,@"(?im)^\s*(?:Title|Program) ID\s*:\s*(?:0x)?([0-9a-f]{16})");
            var type=Regex.Match(text,@"(?im)^\s*Content Type\s*:\s*([a-z]+(?: +[a-z]+)*)");
            var rights=Regex.Match(text,@"(?im)^\s*Rights ID\s*:\s*([0-9a-f]{32})");
            if(!title.Success||!type.Success)throw new IOException("Could not identify an NCA. Check the selected keys and hactool version.");
            return new NcaInfo{Path=path,TitleId=ulong.Parse(title.Groups[1].Value,NumberStyles.HexNumber,CultureInfo.InvariantCulture),ContentType=type.Groups[1].Value.Replace(" ",""),RightsId=rights.Success?rights.Groups[1].Value:""};
        }
        // Switch ticket signature types are little endian. Offsets below are
        // relative to the body after the signature and its 0x40-byte alignment.
        // Native hactool expects the encrypted common title key and decrypts it
        // with prod.keys itself; passing a decrypted key here would decrypt twice.
        public static TicketInfo ParseTicket(byte[] bytes) {
            if(bytes==null||bytes.Length<4||bytes.Length>1024*1024)throw new IOException("Bundled ticket size is invalid.");
            int body;
            uint signature=(uint)bytes[0]|((uint)bytes[1]<<8)|((uint)bytes[2]<<16)|((uint)bytes[3]<<24);
            switch(signature) {
                case 0x10000:case 0x10003:body=0x240;break;
                case 0x10001:case 0x10004:body=0x140;break;
                case 0x10002:case 0x10005:body=0x80;break;
                case 0x10006:body=0x40;break;
                default:throw new IOException("Bundled ticket signature type is unsupported.");
            }
            if(bytes.Length<body+0x180)throw new IOException("Bundled ticket is truncated.");
            if(bytes[body+0x140]!=2)throw new IOException("Bundled ticket is not a Switch ticket.");
            int type=bytes[body+0x141];
            if(type>1)throw new IOException("Bundled ticket title key type is unsupported.");
            string rights=BitConverter.ToString(bytes,body+0x160,16).Replace("-","").ToLowerInvariant();
            if(rights.Trim('0').Length==0)throw new IOException("Bundled ticket has no rights ID.");
            return new TicketInfo {RightsId=rights,Personalized=type==1,
                EncryptedTitleKey=type==0?BitConverter.ToString(bytes,body+0x40,16).Replace("-","").ToLowerInvariant():null};
        }
        void ReadTickets(string folder,IEnumerable<NcaInfo> content) {
            var needed=new HashSet<string>(content.Where(n=>SameGame(n.TitleId)&&!string.IsNullOrEmpty(n.RightsId)).Select(n=>n.RightsId),StringComparer.OrdinalIgnoreCase);
            int imported=0;
            foreach(string path in Development.Files(folder).Where(p=>System.IO.Path.GetExtension(p).Equals(".tik",StringComparison.OrdinalIgnoreCase))) {
                Check();if(new FileInfo(path).Length>1024*1024)throw new IOException("Bundled ticket size is invalid.");
                byte[] bytes=File.ReadAllBytes(path);TicketInfo ticket;
                try{ticket=ParseTicket(bytes);}finally{Array.Clear(bytes,0,bytes.Length);}
                if(!needed.Contains(ticket.RightsId)||titleKeys.ContainsKey(ticket.RightsId))continue;
                if(ticket.Personalized){personalizedTickets.Add(ticket.RightsId);continue;}
                string previous;
                if(ticketKeys.TryGetValue(ticket.RightsId,out previous)&&!previous.Equals(ticket.EncryptedTitleKey,StringComparison.OrdinalIgnoreCase))throw new IOException("Bundled tickets contain conflicting title keys for this content.");
                ticketKeys[ticket.RightsId]=ticket.EncryptedTitleKey;imported++;
            }
            if(imported>0)Report("Using bundled content ticket(s).");
        }
        List<NcaInfo> ReadPackage(string input,string label) {
            input=System.IO.Path.GetFullPath(input);string extension=System.IO.Path.GetExtension(input).ToLowerInvariant();
            string folder=System.IO.Path.Combine(work,label);Directory.CreateDirectory(folder);
            IEnumerable<string> files;
            if(extension==".nca")files=new[]{input};
            else {
                var args=Args(extension==".xci"?"xci":"pfs0",true);
                if(extension==".xci") {
                    long root;
                    using(var stream=File.OpenRead(input))using(var reader=new BinaryReader(stream)){if(stream.Length<0x138)throw new IOException("XCI header is truncated.");stream.Position=0x130;root=checked((long)reader.ReadUInt64());}
                    var entries=ContainerEntries(input,root,true);var secure=entries.SingleOrDefault(e=>e.Name=="secure");
                    if(secure==null)throw new IOException("The XCI has no secure partition.");
                    ContainerEntries(input,secure.Offset,true);args.Add("--securedir="+folder);
                } else {ContainerEntries(input,0,false);args.Add("--pfs0dir="+folder);}
                args.Add(input);Run(args,"Unpacking "+label+" archive…");
                files=Development.Files(folder).Where(p=>System.IO.Path.GetExtension(p).Equals(".nca",StringComparison.OrdinalIgnoreCase));
            }
            var result=new List<NcaInfo>();
            foreach(string file in files.OrderBy(p=>p,StringComparer.OrdinalIgnoreCase)) {
                Check();var args=Args("nca",false);args.Add(file);
                result.Add(ParseInfo(file,Run(args,"Reading "+label+" content…")));
            }
            if(result.Count==0)throw new IOException("No NCA content was found in "+label+".");
            if(extension!=".nca")ReadTickets(folder,result);
            return result;
        }
        static bool SameGame(ulong title) {return (title&~0x1fffUL)==ApplicationId;}
        static NcaInfo ProgramNca(List<NcaInfo> files,string label) {
            var programs=files.Where(n=>n.ContentType.Equals("Program",StringComparison.OrdinalIgnoreCase)&&SameGame(n.TitleId)).ToArray();
            if(programs.Length!=1)throw new IOException("Choose the USA Splatoon 2 "+label+" containing one game program.");return programs[0];
        }
        void ExtractNca(NcaInfo nca,string target,NcaInfo baseNca,bool program) {
            var args=NcaArgs(nca,true);Directory.CreateDirectory(target);
            if(program)args.Add("--exefsdir="+System.IO.Path.Combine(target,"exefs"));
            args.Add("--romfsdir="+System.IO.Path.Combine(target,"romfs"));
            if(baseNca!=null)args.Add("--basenca="+baseNca.Path);
            args.Add(nca.Path);string output=Run(args,program?"Extracting merged game files…":"Extracting DLC files…");
            if(Regex.IsMatch(output,@"(?i)(failed to decrypt|error:|unable to decrypt|corrupt)"))throw new IOException("hactool could not extract the content. Check keys and archive integrity; see the extraction log.");
            if(!Directory.Exists(System.IO.Path.Combine(target,"romfs"))||!Development.Files(System.IO.Path.Combine(target,"romfs")).Any())throw new IOException("hactool produced no RomFS files. Check the selected keys and input archives.");
        }
        public string Execute(HactoolSettings settings) {
            Validate(settings);options=settings;
            result=System.IO.Path.Combine(System.IO.Path.GetFullPath(settings.Output),"Splatoon2-import-"+DateTime.Now.ToString("yyyyMMdd-HHmmss",CultureInfo.InvariantCulture)+"-"+Guid.NewGuid().ToString("N").Substring(0,6));
            Directory.CreateDirectory(result);work=System.IO.Path.Combine(result,"_work");Directory.CreateDirectory(work);
            try {
                if(!string.IsNullOrWhiteSpace(settings.TitleKeys)) {
                    if(new FileInfo(settings.TitleKeys).Length>4*1024*1024)throw new IOException("Title key file is too large.");
                    foreach(string line in File.ReadLines(settings.TitleKeys)) {
                        var m=Regex.Match(line,@"^\s*([0-9a-fA-F]{32})\s*[,=]\s*([0-9a-fA-F]{32})\s*(?:#.*)?$");
                        if(m.Success)titleKeys[m.Groups[1].Value]=m.Groups[2].Value;
                    }
                }
                using(log=new StreamWriter(System.IO.Path.Combine(result,"extraction.log"),false,Encoding.UTF8)) {
                    File.WriteAllText(System.IO.Path.Combine(result,"INCOMPLETE.txt"),"Extraction has not completed. See extraction.log.");
                    NcaInfo baseNca=null,program=null;
                    if(!string.IsNullOrWhiteSpace(settings.BaseGame))baseNca=ProgramNca(ReadPackage(settings.BaseGame,"base"),"base game");
                    program=baseNca;
                    if(!string.IsNullOrWhiteSpace(settings.Update))program=ProgramNca(ReadPackage(settings.Update,"update"),"update");
                    if(program!=null) {
                        string target=System.IO.Path.Combine(result,"extract");ExtractNca(program,target,program==baseNca?null:baseNca,true);
                        string main=System.IO.Path.Combine(target,"exefs","main");
                        using(var stream=File.OpenRead(main))using(var reader=new BinaryReader(stream)) {
                            if(stream.Length<0x60)throw new IOException("Extracted main module is truncated.");
                            stream.Position=0x40;string build=BitConverter.ToString(reader.ReadBytes(32)).Replace("-","").ToLowerInvariant();
                            if(build!=Development.Build)Report("Files extracted; this version needs the USA v5.5.2 update before use with this recomp.");
                        }
                    }
                    var indices=new HashSet<ulong>();int dlcNumber=0;
                    foreach(string dlc in settings.Dlc??new string[0]) {
                        var files=ReadPackage(dlc,"dlc-"+(++dlcNumber));
                        var data=files.Where(n=>SameGame(n.TitleId)&&(n.TitleId&0x1000UL)!=0&&(n.ContentType.Equals("Data",StringComparison.OrdinalIgnoreCase)||n.ContentType.Equals("PublicData",StringComparison.OrdinalIgnoreCase))).ToArray();
                        if(data.Length==0)throw new IOException("Selected DLC does not contain USA Splatoon 2 data.");
                        foreach(var nca in data) {
                            ulong index=nca.TitleId&0xfffUL;if(!indices.Add(index))throw new IOException("The same DLC was selected more than once.");
                            ExtractNca(nca,System.IO.Path.Combine(result,"aoc",index.ToString(CultureInfo.InvariantCulture)),null,false);
                        }
                    }
                    Report("Checking extracted files…");
                    foreach(string file in Development.Files(result)){Check();}
                    File.WriteAllText(System.IO.Path.Combine(result,"README.txt"),"Splatoon 2 extraction\r\nGame: extract\\exefs and extract\\romfs\r\nDLC: aoc\\<index>\\romfs\r\nActive game installation has not been replaced.\r\n");
                }
                log=null;Check();
                // This is our new, verified temporary subtree, never the user's
                // chosen parent or installed game. No links are followed.
                string full=System.IO.Path.GetFullPath(work),parent=System.IO.Path.GetFullPath(result)+System.IO.Path.DirectorySeparatorChar;
                if(!full.StartsWith(parent,StringComparison.OrdinalIgnoreCase)||System.IO.Path.GetFileName(full)!="_work")throw new IOException("Temporary extraction path changed.");
                Development.Plain(full);foreach(string file in Development.Files(full)){};Directory.Delete(full,true);
                File.Delete(System.IO.Path.Combine(result,"INCOMPLETE.txt"));
                progress("Extraction complete: "+result);return result;
            } finally { log=null;titleKeys.Clear();ticketKeys.Clear();personalizedTickets.Clear(); }
        }
    }
}
