using System;
using System.Collections.Generic;
using System.IO;
using System.Linq;
using System.Runtime.InteropServices;
using System.Security.Cryptography;
using System.Text;

namespace Sp2Recomp.Launcher {
    // NUP v1, per a55uka/nup SPEC.md. No keys, NCAs, or firmware are involved.
    public sealed class Nup : IDisposable {
        readonly FileStream stream;
        readonly byte[] toc;
        readonly long blob;
        readonly int dirs,files,dirAt,fileAt,kidAt,strings,stringsSize;
        public sealed class Title {public ulong Id;public uint Version,Root,Exefs,Romfs;public byte Kind;}
        public readonly List<Title> Titles=new List<Title>();
        static uint U32(byte[] b,int p){return BitConverter.ToUInt32(b,p);}
        static long U64(byte[] b,int p){ulong n=BitConverter.ToUInt64(b,p);if(n>long.MaxValue)throw new IOException("NUP offset is too large.");return (long)n;}
        static byte[] Read(Stream input,int size) {var b=new byte[size];for(int at=0;at<size;){int n=input.Read(b,at,size-at);if(n==0)throw new IOException("Truncated NUP.");at+=n;}return b;}
        static int Int(long n){if(n<0||n>int.MaxValue)throw new IOException("NUP table is too large.");return (int)n;}
        public Nup(string path) {
            Development.Plain(path);stream=File.OpenRead(path);
            try {
                byte[] h=Read(stream,128);
                if(h[0]!='N'||h[1]!='U'||h[2]!='P'||h[3]!=1||BitConverter.ToUInt16(h,4)!=128||U64(h,8)!=128||U32(h,76)!=0)throw new IOException("Not a supported NUP v1 package.");
                long size=U64(h,16);blob=U64(h,56);
                if(size<48||size>128*1024*1024||U64(h,64)!=stream.Length||blob<128+size||blob>stream.Length||blob%16!=0)throw new IOException("NUP header is invalid or incomplete.");
                toc=Read(stream,(int)size);
                using(var hash=SHA256.Create()){byte[] digest=hash.ComputeHash(toc);for(int j=0;j<32;j++)if(digest[j]!=h[24+j])throw new IOException("NUP table checksum mismatch.");}
                uint titles=U32(toc,4);
                if(Encoding.ASCII.GetString(toc,0,3)!="TOC"||toc[3]!=1||titles==0||titles>64||titles!=U32(h,72))throw new IOException("Invalid NUP title table.");
                dirs=Int(U64(toc,8));files=Int(U64(toc,16));strings=Int(U64(toc,24));stringsSize=Int(U64(toc,32));
                dirAt=checked(48+(int)titles*64);fileAt=checked(dirAt+dirs*24);kidAt=checked(fileAt+files*80);
                if(dirs==0||dirs>1000000||files>1000000||kidAt>strings||strings>toc.Length-stringsSize||(strings-kidAt)%4!=0)throw new IOException("NUP tables are out of bounds.");
                for(int i=0;i<titles;i++){int at=48+i*64;var title=new Title{Id=BitConverter.ToUInt64(toc,at),Root=U32(toc,at+8),Exefs=U32(toc,at+12),Romfs=U32(toc,at+16),Version=U32(toc,at+20),Kind=toc[at+24]};
                    if(title.Root>=dirs||title.Exefs!=uint.MaxValue&&title.Exefs>=dirs||title.Romfs!=uint.MaxValue&&title.Romfs>=dirs||title.Kind>2)throw new IOException("Unsupported NUP title record.");Titles.Add(title);}
            } catch {stream.Dispose();throw;}
        }
        string Name(int at) {
            int start=Int(U32(toc,at)),size=Int(U32(toc,at+4));
            if(start>stringsSize-size||size==0||size>1024)throw new IOException("Invalid NUP file name.");
            string name=new UTF8Encoding(false,true).GetString(toc,strings+start,size);HactoolImport.SafeName(name);return name;
        }
        public void Extract(Title title,string destination,Action<string> report) {
            if(title.Exefs!=uint.MaxValue)Tree(title.Exefs,Path.Combine(destination,"exefs"),new HashSet<uint>(),0,report);
            if(title.Romfs!=uint.MaxValue)Tree(title.Romfs,Path.Combine(destination,"romfs"),new HashSet<uint>(),0,report);
        }
        void Tree(uint dir,string output,HashSet<uint> ancestors,int depth,Action<string> report) {
            if(depth>100||!ancestors.Add(dir)||dir>=dirs)throw new IOException("NUP contains a directory cycle or excessive depth.");
            Directory.CreateDirectory(output);Development.Plain(output);
            int row=checked(dirAt+(int)dir*24),first=Int(U32(toc,row+8)),count=Int(U32(toc,row+12));
            if(first>(strings-kidAt)/4-count)throw new IOException("NUP children are out of bounds.");
            var names=new HashSet<string>(StringComparer.OrdinalIgnoreCase);
            for(int i=0;i<count;i++) {
                uint node=U32(toc,kidAt+(first+i)*4);
                if(node>=(long)dirs+files)throw new IOException("NUP child is out of bounds.");
                int at=node<dirs?dirAt+(int)node*24:fileAt+((int)node-dirs)*80;
                string name=Name(at);if(!names.Add(name))throw new IOException("NUP has colliding file names on Windows.");
                string path=Path.Combine(output,name);
                if(node<dirs)Tree(node,path,ancestors,depth+1,report);else ExtractFile(at,path);
            }
            ancestors.Remove(dir);report("Extracting NUP files…");
        }
        void ExtractFile(int row,string path) {
            long size=U64(toc,row+8),offset=U64(toc,row+16),stored=U64(toc,row+24);byte codec=toc[row+64];
            if(size>64L*1024*1024*1024||stored>stream.Length||offset>stream.Length-stored||stored!=0&&offset<blob||codec>1||toc[row+65]!=0||codec==0&&stored!=size)throw new IOException("Invalid NUP file extent.");
            stream.Position=offset;
            using(var output=new FileStream(path,FileMode.CreateNew,FileAccess.Write)) {
                if(codec==0){byte[] buffer=new byte[128*1024];long left=size;while(left>0){int n=stream.Read(buffer,0,(int)Math.Min(left,buffer.Length));if(n==0)throw new IOException("Truncated NUP extent.");output.Write(buffer,0,n);left-=n;}}
                else Zstd.Copy(stream,stored,output,size);
            }
            using(var hash=SHA256.Create())using(var input=File.OpenRead(path)) {byte[] digest=hash.ComputeHash(input);for(int j=0;j<32;j++)if(digest[j]!=toc[row+32+j])throw new IOException("NUP file checksum mismatch.");}
        }
        public void Dispose(){stream.Dispose();}
    }
    static class Zstd {
        [StructLayout(LayoutKind.Sequential)] struct Buffer {public IntPtr Data;public UIntPtr Size,Position;}
        [DllImport("libzstd.dll",CallingConvention=CallingConvention.Cdecl)] static extern IntPtr ZSTD_createDStream();
        [DllImport("libzstd.dll",CallingConvention=CallingConvention.Cdecl)] static extern UIntPtr ZSTD_freeDStream(IntPtr state);
        [DllImport("libzstd.dll",CallingConvention=CallingConvention.Cdecl)] static extern UIntPtr ZSTD_initDStream(IntPtr state);
        [DllImport("libzstd.dll",CallingConvention=CallingConvention.Cdecl)] static extern UIntPtr ZSTD_DCtx_setParameter(IntPtr state,int parameter,int value);
        [DllImport("libzstd.dll",CallingConvention=CallingConvention.Cdecl)] static extern UIntPtr ZSTD_decompressStream(IntPtr state,ref Buffer output,ref Buffer input);
        [DllImport("libzstd.dll",CallingConvention=CallingConvention.Cdecl)] static extern uint ZSTD_isError(UIntPtr code);
        public static void Copy(Stream source,long stored,Stream target,long expected) {
            IntPtr state=ZSTD_createDStream();if(state==IntPtr.Zero)throw new IOException("Cannot initialize Zstandard.");
            var input=new byte[128*1024];var output=new byte[128*1024];var ih=GCHandle.Alloc(input,GCHandleType.Pinned);var oh=GCHandle.Alloc(output,GCHandleType.Pinned);
            try {
                if(ZSTD_isError(ZSTD_initDStream(state))!=0)throw new IOException("Cannot initialize Zstandard.");
                if(ZSTD_isError(ZSTD_DCtx_setParameter(state,100,28))!=0)throw new IOException("Cannot limit the Zstandard window.");
                ulong status=1;long written=0;
                while(stored>0) {
                    int n=source.Read(input,0,(int)Math.Min(stored,input.Length));if(n==0)throw new IOException("Truncated compressed NUP.");stored-=n;
                    var ib=new Buffer{Data=ih.AddrOfPinnedObject(),Size=(UIntPtr)(uint)n};
                    do {
                        var ob=new Buffer{Data=oh.AddrOfPinnedObject(),Size=(UIntPtr)(uint)output.Length};ulong before=ib.Position.ToUInt64();
                        var result=ZSTD_decompressStream(state,ref ob,ref ib);if(ZSTD_isError(result)!=0)throw new IOException("Corrupt compressed NUP.");status=result.ToUInt64();
                        int bytes=(int)ob.Position.ToUInt64();written=checked(written+bytes);if(written>expected)throw new IOException("Compressed NUP exceeds its declared size.");target.Write(output,0,bytes);
                        if(status==0){if(stored!=0||ib.Position.ToUInt64()!=ib.Size.ToUInt64())throw new IOException("Unexpected trailing compressed NUP data.");break;}
                        if(before==ib.Position.ToUInt64()&&bytes==0)throw new IOException("Compressed NUP made no progress.");
                        if(ib.Position.ToUInt64()==ib.Size.ToUInt64()&&bytes<output.Length)break;
                    }while(true);
                }
                if(status!=0||written!=expected)throw new IOException("Compressed NUP length mismatch.");
            } finally {ih.Free();oh.Free();ZSTD_freeDStream(state);}
        }
    }
}
