using System;
using System.IO;
using System.Security.Cryptography;

namespace Sp2Recomp.Launcher {
    // NSO segments are raw or LZ4 blocks. The resulting images are checked against
    // the same manifest the existing launcher uses, before they can be started.
    public static class Nso {
        static int U(byte[] b,int at) {uint n=BitConverter.ToUInt32(b,at);if(n>int.MaxValue)throw new IOException("NSO field is too large.");return (int)n;}
        static int Length(byte[] input,ref int at,int length) {
            if(length==15) {int next;do{if(at>=input.Length)throw new IOException("Truncated LZ4 length.");next=input[at++];length=checked(length+next);}while(next==255);}
            return length;
        }
        public static byte[] Lz4(byte[] input,int size) {
            if(size<0||size>512*1024*1024)throw new IOException("NSO segment is too large.");
            var output=new byte[size];int at=0,pos=0;
            while(at<input.Length) {
                byte token=input[at++];int literals=Length(input,ref at,token>>4);
                if(literals>input.Length-at||literals>size-pos)throw new IOException("LZ4 literals are out of bounds.");
                Buffer.BlockCopy(input,at,output,pos,literals);at+=literals;pos+=literals;
                if(at==input.Length)break;
                if(at>input.Length-2)throw new IOException("Truncated LZ4 match.");
                int distance=input[at]|input[at+1]<<8;at+=2;
                int count=checked(Length(input,ref at,token&15)+4);
                if(distance==0||distance>pos||count>size-pos)throw new IOException("LZ4 match is out of bounds.");
                for(int i=0;i<count;i++){output[pos]=output[pos-distance];pos++;}
            }
            if(pos!=size)throw new IOException("LZ4 segment length mismatch.");return output;
        }
        public static void Image(string source,string destination,ModuleImage expected) {
            Development.Plain(source);if(new FileInfo(source).Length>512*1024*1024)throw new IOException("NSO module is too large.");byte[] raw=File.ReadAllBytes(source);
            if(raw.Length<0x100||System.Text.Encoding.ASCII.GetString(raw,0,4)!="NSO0")throw new IOException("Expected an NSO module in exefs.");
            if(BitConverter.ToString(raw,0x40,32).Replace("-","").ToLowerInvariant()!=expected.BuildId)throw new IOException("Wrong game module build. This port needs USA v5.5.2.");
            if(expected.ImageSize<=0||expected.ImageSize>512*1024*1024)throw new IOException("Module image is too large.");
            var image=new byte[(int)expected.ImageSize];uint flags=BitConverter.ToUInt32(raw,12);
            using(var hash=SHA256.Create()) {
                for(int i=0;i<3;i++) {
                    int file=U(raw,0x10+i*16),memory=U(raw,0x14+i*16),size=U(raw,0x18+i*16);
                    int stored=(flags&(1u<<i))!=0?U(raw,0x60+i*4):size;
                    if(file>raw.Length-stored||memory>image.Length-size||size<0||stored<0)throw new IOException("NSO segment is out of bounds.");
                    byte[] segment=new byte[stored];Buffer.BlockCopy(raw,file,segment,0,stored);
                    if((flags&(1u<<i))!=0)segment=Lz4(segment,size);
                    byte[] digest=hash.ComputeHash(segment);
                    for(int j=0;j<32;j++)if(digest[j]!=raw[0xa0+i*32+j])throw new IOException("NSO segment checksum mismatch.");
                    Buffer.BlockCopy(segment,0,image,memory,size);
                }
                string actual=BitConverter.ToString(hash.ComputeHash(image)).Replace("-","").ToLowerInvariant();
                if(actual!=expected.ImageHash)throw new IOException("Module image checksum mismatch.");
            }
            Directory.CreateDirectory(Path.GetDirectoryName(destination));File.WriteAllBytes(destination,image);
        }
    }
}
