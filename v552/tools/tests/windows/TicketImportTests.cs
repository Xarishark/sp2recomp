using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.IO;
using System.Linq;
using System.Text;
using Sp2Recomp.Launcher;

// Synthetic archives and keys only. The child mode emulates native hactool;
// no game process is started and no installed player files are read.
public static class TicketImportTests {
    const string Rights="01003bc0000a08000000000000000003";
    const string Key="00112233445566778899aabbccddeeff";
    static int checks;
    static void Check(bool ok,string message){checks++;if(!ok)throw new Exception(message);}
    static void Reject(Action action,string message,string contains=null){
        try{action();}catch(IOException e){Check(contains==null||e.Message.Contains(contains),message+": wrong error");return;}
        throw new Exception(message+": accepted invalid input");
    }
    static byte[] Hex(string s){return Enumerable.Range(0,s.Length/2).Select(i=>Convert.ToByte(s.Substring(i*2,2),16)).ToArray();}
    static byte[] Ticket(uint signature=0x10004,string rights=Rights,int type=0,string key=Key){
        int body=signature==0x10000||signature==0x10003?0x240:signature==0x10001||signature==0x10004?0x140:signature==0x10006?0x40:0x80;
        var b=new byte[body+0x180];Buffer.BlockCopy(BitConverter.GetBytes(signature),0,b,0,4);
        b[body+0x140]=2;b[body+0x141]=(byte)type;b[body+0x145]=3;
        Buffer.BlockCopy(Hex(rights),0,b,body+0x160,16);Buffer.BlockCopy(Hex(key),0,b,body+0x40,16);return b;
    }
    static string Package(string root,string name,params KeyValuePair<string,byte[]>[] entries){
        string path=Path.Combine(root,name+".nsp");byte[] names=Encoding.UTF8.GetBytes(string.Join("\0",entries.Select(e=>e.Key))+"\0");
        using(var w=new BinaryWriter(File.Create(path))){
            w.Write(Encoding.ASCII.GetBytes("PFS0"));w.Write(entries.Length);w.Write(names.Length);w.Write(0);
            ulong offset=0;uint index=0;
            foreach(var e in entries){w.Write(offset);w.Write((ulong)e.Value.Length);w.Write(index);w.Write(0);offset+=(ulong)e.Value.Length;index+=(uint)Encoding.UTF8.GetByteCount(e.Key)+1;}
            w.Write(names);foreach(var e in entries)w.Write(e.Value);
        }return path;
    }
    static KeyValuePair<string,byte[]> FileEntry(string name,byte[] bytes){return new KeyValuePair<string,byte[]>(name,bytes);}
    static KeyValuePair<string,byte[]> Nca(string name,string rights=Rights,string type="Program",string title="01003bc0000a0000",string mode="base"){
        return FileEntry(name+".nca",Encoding.ASCII.GetBytes(title+"|"+type+"|"+rights+"|"+mode));
    }
    static int Fixture(string[] args){
        string path=args.Last();string type=args[Array.IndexOf(args,"-t")+1];
        if(type=="pfs0"){
            string folder=args.First(a=>a.StartsWith("--pfs0dir=")).Substring(10);Directory.CreateDirectory(folder);
            using(var input=File.OpenRead(path))foreach(var e in HactoolImport.ContainerEntries(path,0,false)){
                input.Position=e.Offset;var b=new byte[(int)e.Size];int at=0;while(at<b.Length){int n=input.Read(b,at,b.Length-at);if(n==0)return 20;at+=n;}
                File.WriteAllBytes(Path.Combine(folder,e.Name),b);
            }return 0;
        }
        string[] f=File.ReadAllText(path).Split('|');
        if(args.Contains("-i")){Console.WriteLine("Title ID: "+f[0]+"\nContent Type: "+f[1]+"\nRights ID: "+f[2]);return 0;}
        bool encrypted=f[2].Trim('0').Length>0;
        if(encrypted&&!args.Contains("--titlekey="+Key))return 21;
        if(!encrypted&&args.Any(a=>a.StartsWith("--titlekey=")))return 22;
        if(f[3]=="update"&&!args.Any(a=>a.StartsWith("--basenca=")))return 23;
        // Deliberate synthetic key output checks redaction on success and failure.
        Console.WriteLine("Titlekey: "+Key);
        if(f[3]=="fail"){Console.Error.WriteLine("error: fixture failed "+Key);return 24;}
        foreach(string arg in args.Where(a=>a.StartsWith("--exefsdir=")||a.StartsWith("--romfsdir="))){
            string folder=arg.Substring(arg.IndexOf('=')+1);Directory.CreateDirectory(folder);
            if(arg.StartsWith("--romfsdir="))File.WriteAllText(Path.Combine(folder,"fixture.txt"),"asset");
            else{var b=new byte[0x100];Buffer.BlockCopy(Hex(Development.Build),0,b,0x40,32);File.WriteAllBytes(Path.Combine(folder,"main"),b);}
        }return 0;
    }
    static HactoolSettings Settings(string root,string game){return new HactoolSettings{Tool=Process.GetCurrentProcess().MainModule.FileName,Keys=Path.Combine(root,"prod.keys"),BaseGame=game,Output=root};}
    public static int Main(string[] args){
        if(args.Contains("-t"))return Fixture(args);
        try{
            string root=Path.GetFullPath(args[0]);Directory.CreateDirectory(root);File.WriteAllText(Path.Combine(root,"prod.keys"),"synthetic fixture only");
            foreach(uint sig in new uint[]{0x10000,0x10001,0x10002,0x10003,0x10004,0x10005,0x10006}){
                var t=HactoolImport.ParseTicket(Ticket(sig));Check(t.RightsId==Rights&&t.EncryptedTitleKey==Key&&!t.Personalized,"Signature layout "+sig);
            }
            var personal=HactoolImport.ParseTicket(Ticket(type:1));Check(personal.Personalized&&personal.EncryptedTitleKey==null,"Personalized bytes treated as common key");
            Reject(()=>HactoolImport.ParseTicket(new byte[3]),"Short signature");
            Reject(()=>HactoolImport.ParseTicket(new byte[1024*1024+1]),"Oversized ticket");
            var bad=Ticket();bad[0]=0;bad[1]=1;bad[2]=0;bad[3]=4;Reject(()=>HactoolImport.ParseTicket(bad),"Wrong byte order");
            Reject(()=>HactoolImport.ParseTicket(Ticket().Take(0x2bf).ToArray()),"Truncated body");
            bad=Ticket();bad[0x280]=1;Reject(()=>HactoolImport.ParseTicket(bad),"Wrong ticket version");
            Reject(()=>HactoolImport.ParseTicket(Ticket(type:2)),"Unknown key type");
            Reject(()=>HactoolImport.ParseTicket(Ticket(rights:new string('0',32))),"Empty rights ID");
            string game=Package(root,"common",Nca("program"),FileEntry("content.tik",Ticket()));
            var settings=Settings(root,game);string output=new HactoolImport(null).Execute(settings);
            Check(File.Exists(Path.Combine(output,"extract/exefs/main")),"Common ticket extraction without title.keys");
            Check(!Directory.Exists(Path.Combine(output,"_work")),"Successful import retains ticket scratch");
            Check(!File.ReadAllText(Path.Combine(output,"extraction.log")).Contains(Key),"Success log leaked key");
            string update=Package(root,"update",Nca("patch",mode:"update"),FileEntry("patch.tik",Ticket()));
            string dlcRights="01003bc0000a10010000000000000003";
            string dlc=Package(root,"dlc",Nca("dlc",dlcRights,"Data","01003bc0000a1001"),FileEntry("dlc.tik",Ticket(rights:dlcRights)));
            settings=Settings(root,Package(root,"base",Nca("base",new string('0',32))));settings.Update=update;settings.Dlc=new[]{dlc};
            output=new HactoolImport(null).Execute(settings);Check(File.Exists(Path.Combine(output,"aoc/1/romfs/fixture.txt")),"Update merge and DLC tickets");
            string noTicket=Package(root,"missing",Nca("program"));
            Reject(()=>new HactoolImport(null).Execute(Settings(root,noTicket)),"Missing ticket/key", "No usable bundled ticket");
            string unrelated=Package(root,"unrelated",Nca("program"),FileEntry("other.tik",Ticket(rights:dlcRights)));
            Reject(()=>new HactoolImport(null).Execute(Settings(root,unrelated)),"Unrelated ticket accepted", "No usable bundled ticket");
            string personalized=Package(root,"personalized",Nca("program"),FileEntry("personal.tik",Ticket(type:1)));
            Reject(()=>new HactoolImport(null).Execute(Settings(root,personalized)),"Personalized ticket fallback", "personalized ticket");
            string title=Path.Combine(root,"title.keys");File.WriteAllText(title,Rights+" = "+Key+"\n");string original=File.ReadAllText(title);
            settings=Settings(root,personalized);settings.TitleKeys=title;output=new HactoolImport(null).Execute(settings);
            Check(File.Exists(Path.Combine(output,"extract/exefs/main")),"Explicit title.keys fallback");
            settings=Settings(root,noTicket);settings.TitleKeys=title;new HactoolImport(null).Execute(settings);Check(File.ReadAllText(title)==original,"Shared keys were modified");
            string conflict=Package(root,"conflict",Nca("program"),FileEntry("one.tik",Ticket()),FileEntry("two.tik",Ticket(key:new string('1',32))));
            Reject(()=>new HactoolImport(null).Execute(Settings(root,conflict)),"Conflicting tickets", "conflicting");
            settings=Settings(root,conflict);settings.TitleKeys=title;new HactoolImport(null).Execute(settings);Check(true,"Explicit key precedence");
            string fail=Package(root,"fail",Nca("program",mode:"fail"),FileEntry("content.tik",Ticket()));
            Reject(()=>new HactoolImport(null).Execute(Settings(root,fail)),"hactool failure", "failed (exit 24)");
            Check(Directory.GetFiles(root,"extraction.log",SearchOption.AllDirectories).All(p=>!File.ReadAllText(p).Contains(Key)),"Failure log leaked key");
            Console.WriteLine("PASS "+checks+" ticket/import checks");return 0;
        }catch(Exception e){Console.Error.WriteLine(HactoolImport.Redact(e.Message));return 1;}
    }
}
