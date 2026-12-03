using System;
using System.IO;
using System.Linq;
using System.Threading;
using Sp2Recomp.Launcher;
public static class PreparationCacheTests {
    static int checks;
    static void Check(bool condition,string message){if(!condition)throw new Exception(message);++checks;}
    static string Sha(string p){return Development.Hash(p);}
    public static int Main(string[] args) {
        string root=Path.GetFullPath(args[0]);Directory.CreateDirectory(root);
        var magic=new byte[]{3,2,35,7,0,0,1,0,0,0,0,0,1,0,0,0,0,0,0,0};
        for(int i=1;i<=2048;++i) {
            string hash=i.ToString("x16"),dir=Path.Combine(root,"runtime",hash);Directory.CreateDirectory(dir);
            File.WriteAllBytes(Path.Combine(dir,hash+".spv"),magic);
            File.WriteAllText(Path.Combine(dir,"results.tsv"),"hash\tstatus\tspv_bytes\tresources\n"+hash+"\tok\t20\t\n");
        }
        long done=-1,total=-1;int reports=0;
        Action<long,long> progress=(d,t)=>{Check(d>=done&&d<=t&&t==2048,"Invalid cache progress");done=d;total=t;++reports;};
        Preparation.RecordCache(root,"fixture","fixture",progress,CancellationToken.None);
        Check(done==total&&reports>2,"No intermediate/final cache progress");
        done=-1;reports=0;
        Check(Preparation.CurrentCache(root,"fixture",progress,CancellationToken.None),"Valid large cache rejected");
        Check(done==2048&&reports>2,"No cache verification progress");
        string receipt=Path.Combine(root,"launcher-preparation-v1.xml"),receiptHash=Sha(receipt);
        foreach(bool record in new[]{false,true}) {
            using(var stop=new CancellationTokenSource()) {
                bool canceled=false;
                try {
                    Action<long,long> cancel=(d,t)=>{if(d>=64)stop.Cancel();};
                    if(record)Preparation.RecordCache(root,"fixture","fixture",cancel,stop.Token);
                    else Preparation.CurrentCache(root,"fixture",cancel,stop.Token);
                }catch(OperationCanceledException){canceled=true;}
                Check(canceled,"Cancellation was swallowed");Check(Sha(receipt)==receiptHash,"Canceled check replaced receipt");
            }
        }
        string stage=Path.Combine(root,"runtime","0000000000000001"),spv=Path.Combine(stage,"0000000000000001.spv");
        DateTime ticks=File.GetLastWriteTimeUtc(spv);
        File.WriteAllBytes(spv,new byte[20]);File.SetLastWriteTimeUtc(spv,ticks);
        Check(!Preparation.CurrentCache(root,"fixture"),"Bad SPIR-V magic with preserved size/timestamp accepted");
        File.WriteAllBytes(spv,magic);File.SetLastWriteTimeUtc(spv,ticks);
        Check(Preparation.CurrentCache(root,"fixture"),"Restored shader rejected");
        File.Move(spv,spv+".before");Check(!Preparation.CurrentCache(root,"fixture"),"Missing shader accepted");File.Move(spv+".before",spv);
        string metadata=Path.Combine(stage,"results.tsv"),text=File.ReadAllText(metadata);ticks=File.GetLastWriteTimeUtc(metadata);
        File.AppendAllText(metadata,"changed");Check(!Preparation.CurrentCache(root,"fixture"),"Changed metadata accepted");
        File.WriteAllText(metadata,text);File.SetLastWriteTimeUtc(metadata,ticks);
        Check(Preparation.CurrentCache(root,"fixture"),"Restored metadata rejected");
        var saved=Storage.Read<PreparationReceipt>(receipt);saved.Stages[0].Spv="../outside.spv";Storage.Write(receipt,saved);
        Check(!Preparation.CurrentCache(root,"fixture"),"Receipt traversal accepted");
        Preparation.RecordCache(root,"fixture","fixture");
        Check(Preparation.CurrentCache(root,"fixture"),"Rebuilt receipt rejected");
        Check(Preparation.QuickCurrent(root,"quick-fixture",CancellationToken.None),"Completed index not adopted");
        Directory.Move(Path.Combine(root,"runtime"),Path.Combine(root,"runtime-held"));
        Check(Preparation.QuickCurrent(root,"quick-fixture",CancellationToken.None),"Quick check opened shader directories");
        Check(!Preparation.CurrentCache(root,"fixture"),"Full verification missed absent shaders");
        Directory.Move(Path.Combine(root,"runtime-held"),Path.Combine(root,"runtime"));
        Check(!Preparation.QuickCurrent(root,"changed-install",CancellationToken.None),"Changed installation accepted");
        Preparation.InvalidateQuick(root);
        Check(!Preparation.QuickCurrent(root,"quick-fixture",CancellationToken.None),"Invalid marker adopted old index");
        Preparation.RecordQuick(root,"quick-fixture",CancellationToken.None);
        Check(Preparation.QuickCurrent(root,"quick-fixture",CancellationToken.None),"New quick marker rejected");
        using(var canceled=new CancellationTokenSource()) {
            canceled.Cancel();bool threw=false;try{Preparation.CurrentCache(root,"fixture",null,canceled.Token);}catch(OperationCanceledException){threw=true;}
            Check(threw,"Already-canceled token was swallowed");
        }
        Console.WriteLine("PASS: "+checks+" large-cache progress, cancellation and integrity checks; synthetic fixtures retained at "+root);return 0;
    }
}
