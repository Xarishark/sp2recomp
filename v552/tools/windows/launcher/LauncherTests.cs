using System;
using System.Diagnostics;
using System.IO;
using System.Linq;
using System.Runtime.Serialization.Json;
using System.Text;
using System.Threading;

namespace Sp2Recomp.Launcher {
    public static class LauncherTests {
        static void Assert(bool condition,string message) { if(!condition)throw new Exception(message); }
        static void WriteJson<T>(string path,T value) { using(var stream=File.Create(path))new DataContractJsonSerializer(typeof(T)).WriteObject(stream,value); }
        static int Count(string path) { return File.Exists(path)?File.ReadAllLines(path).Length:0; }
        static Session Run(Settings settings,string root,string name) {
            string config=Path.Combine(root,name+".settings.xml"),session=Path.Combine(root,name+".session.xml");
            Storage.Write(config,settings); Game.RunSession(config,session,()=>8UL<<30); return Storage.Read<Session>(session);
        }
        public static int Run(string fixtureExe,string report) {
            string root=Path.Combine(Path.GetDirectoryName(Path.GetFullPath(report)),"fixture & spaced path-"+Guid.NewGuid().ToString("N"));
            try {
                Directory.CreateDirectory(Path.Combine(root,"private/analysis")); Directory.CreateDirectory(Path.Combine(root,"private/extract/romfs"));
                Directory.CreateDirectory(Path.Combine(root,"private/shader-compiler")); Directory.CreateDirectory(Path.Combine(root,"private/user/save"));
                File.WriteAllText(Path.Combine(root,"private/user/save/preserve.dat"),"DO NOT CHANGE");
                string saveHash=Development.Hash(Path.Combine(root,"private/user/save/preserve.dat"));
                string main=Path.Combine(root,"private/analysis/main.bin"),sdk=Path.Combine(root,"private/analysis/sdk.bin");
                File.WriteAllText(main,"main fixture");File.WriteAllText(sdk,"sdk fixture");
                var manifest=new ModuleManifest {Main=new ModuleImage{BuildId=Development.Build,ImageHash=Development.Hash(main),ImageSize=new FileInfo(main).Length},Sdk=new ModuleImage{BuildId="sdk fixture",ImageHash=Development.Hash(sdk),ImageSize=new FileInfo(sdk).Length}};
                string manifestPath=Path.Combine(root,"modules.json");WriteJson(manifestPath,manifest);
                File.WriteAllText(Path.Combine(root,"private/shader-compiler/bundle.json"),"fixture compiler identity");
                string asset=Path.Combine(root,"private/extract/romfs/test.szs");File.WriteAllText(asset,"fixture asset only");
                File.WriteAllText(Path.Combine(root,"SDL3.dll"),"fixture");File.Copy(fixtureExe,Path.Combine(root,"sp2-v552.exe"));
                var settings=new Settings {GameDirectory=root,Executable="sp2-v552.exe"};
                Assert(Game.FindBuild(root)=="sp2-v552.exe"&&Game.Validate(settings)==null,"Valid 5.5.2 defaults rejected");Development.VerifyImages(settings);
                File.AppendAllText(main,"tamper");bool rejected=false;try{Development.VerifyImages(settings);}catch(IOException){rejected=true;}Assert(rejected,"Analysis mismatch accepted");File.WriteAllText(main,"main fixture");
                foreach(var invalid in new[]{"", "-1","0,32","1,1","255","256","32,","1,2,3,4,5"," 32","112","114","122"})Assert(!InputOptions.Valid(invalid),"Invalid/reserved key accepted: "+invalid);
                InputOptions.Assign(settings,"B","71");InputOptions.Assign(settings,"ZR","4");InputOptions.Assign(settings,"STICK_R","86");InputOptions.Assign(settings,"DPAD_UP","84");
                Assert(InputOptions.Codes(settings,"A")=="70"&&InputOptions.Codes(settings,"ZL")=="16,90","Runtime/UI defaults mismatch");
                new LauncherWindow(true).VerifyInputsUi();
                new LauncherWindow(true).VerifyUltrawideUi();
                var visualLegacy = new Settings { GameDirectory=root, Executable="sp2-v552.exe" };
                Assert(visualLegacy.Ultrawide == null && Game.StartInfo(visualLegacy).EnvironmentVariables["NX_SP2_ULTRAWIDE"] == "0", "Legacy ultrawide default changed");
                foreach(bool enabled in new[]{false,true}) {
                    settings.Ultrawide=enabled;
                    string graphics=Path.Combine(root,"graphics-roundtrip.xml");Storage.Write(graphics,settings);
                    var copy=Storage.Read<Settings>(graphics);var launch=Game.StartInfo(copy);
                    Assert(copy.Ultrawide==enabled && launch.EnvironmentVariables["NX_SP2_ULTRAWIDE"]==(enabled?"1":"0"),"Ultrawide roundtrip failed");
                    Assert(launch.EnvironmentVariables["NX_RESOLUTION"]==(enabled?"2580x1080":"1920x1080"),"Window aspect did not follow option");
                    Assert(launch.EnvironmentVariables["NX_SP2_RES_2580"]=="1"&&launch.EnvironmentVariables["NX_SP2_LOD_MOD"]=="1","Aspect toggle changed independent visual options");
                    Assert(launch.EnvironmentVariables["NX_BIND_B"]=="71" && launch.EnvironmentVariables["NX_BIND_ZR"]=="4","Graphics toggle changed input bindings");
                }
                string[] inherited={"NX_PLAZA_60FPS","NX_SYNC_CHUNKS","NX_HEADLESS","NX_INPUT_SCRIPT","NX_BIND_B"};
                var old=inherited.ToDictionary(k=>k,k=>Environment.GetEnvironmentVariable(k));
                try {
                    foreach(string key in inherited)Environment.SetEnvironmentVariable(key,"inherited");
                    var start=Game.StartInfo(settings);
                    Assert(start.EnvironmentVariables["NX_BIND_B"]=="71"&&start.EnvironmentVariables["NX_BIND_ZR"]=="4","Saved bindings not forwarded");
                    foreach(string key in inherited.Where(k=>k!="NX_BIND_B"))Assert(!start.EnvironmentVariables.ContainsKey(key),"Inherited diagnostics or v1 patch retained");
                    Assert(start.EnvironmentVariables["NX_MEM_LIMIT_GB"]=="8"&&start.EnvironmentVariables["NX_DATA_ROOT"]==Path.Combine(root,"private"),"Safety limit/data root changed");
                } finally {foreach(var pair in old)Environment.SetEnvironmentVariable(pair.Key,pair.Value);}
                var migrated=new Settings {GameDirectory=root,Executable="sp2-v552.exe"};
                var legacy=new Settings {GameDirectory=@"C:\sp2stage\sp2win",Executable="sp2.exe",MemoryGB=13};InputOptions.Assign(legacy,"B","71");Game.CopyInputs(legacy,migrated);
                Assert(migrated.GameDirectory==root&&migrated.Executable=="sp2-v552.exe"&&migrated.MemoryGB==8&&InputOptions.Codes(migrated,"B")=="71","Migration mixed versions or lost controls");
                string config=Path.Combine(root,"roundtrip.xml");Storage.Write(config,settings);Storage.Write(config,settings);Assert(InputOptions.Codes(Storage.Read<Settings>(config),"STICK_R")=="86","Settings roundtrip failed");
                bool low=false;try{Development.RequireMemory(4UL<<30);}catch(InvalidOperationException){low=true;}Assert(low,"Low RAM accepted");Development.RequireMemory(5UL<<30);
                settings.MemoryGB=13;Assert(Game.Validate(settings)!=null,"Unapproved memory cap accepted");settings.MemoryGB=8;
                settings.Executable="..\\sp2-v552.exe";Assert(Game.Validate(settings)!=null,"Traversal accepted");settings.Executable="sp2-v552.exe";
                Assert(!Preparation.Current(root),"First run incorrectly marked complete");
                string lowConfig=Path.Combine(root,"low.settings.xml"),lowSession=Path.Combine(root,"low.session.xml");Storage.Write(lowConfig,settings);
                Assert(Game.RunSession(lowConfig,lowSession,()=>4UL<<30)==1&&!File.Exists(Path.Combine(root,"prepared.txt"))&&!File.Exists(Path.Combine(root,"played.txt")),"Low-memory session started a process");
                using(var held=new ManualResetEvent(false))using(var release=new ManualResetEvent(false)) {
                    var owner=new Thread(()=>{using(var mutex=new Mutex(false,Game.LockName(root))){mutex.WaitOne();held.Set();release.WaitOne();mutex.ReleaseMutex();}});owner.Start();
                    Assert(held.WaitOne(5000),"Fixture lock did not start");
                    try{Assert(Game.RunSession(lowConfig,Path.Combine(root,"duplicate.xml"),()=>8UL<<30)==1&&!File.Exists(Path.Combine(root,"prepared.txt")),"Concurrent preparation was allowed");}
                    finally{release.Set();owner.Join();}
                }
                var first=Run(settings,root,"first");Assert(first.State=="Ended"&&first.ExitCode==7,"First launch failed: "+first.Message);
                Assert(Game.SessionOwnerAlive(first),"Preparation runner identity was lost");first.RunnerStartedTicks++;Assert(!Game.SessionOwnerAlive(first),"Reused runner PID accepted");
                Assert(Count(Path.Combine(root,"prepared.txt"))==1&&Count(Path.Combine(root,"played.txt"))==1,"First-run preparation/launch sequence incorrect");
                Assert(Preparation.Current(root),"Successful preparation not remembered");
                var second=Run(settings,root,"second");Assert(second.State=="Ended"&&second.ExitCode==7,"Cached launch failed");
                Assert(Count(Path.Combine(root,"prepared.txt"))==1&&Count(Path.Combine(root,"played.txt"))==2,"Cached launch unnecessarily prepared");
                string actual=File.ReadAllText(Path.Combine(root,"actual-environment.txt"));Assert(actual.Contains("NX_BIND_B=71")&&actual.Contains("NX_BIND_ZR=4")&&actual.Contains("NX_BIND_DPAD_UP=84")&&actual.Contains("NX_MEM_LIMIT_GB=8"),"Actual child lost settings");
                string log=File.ReadAllText(first.Log);Assert(log.Contains("FIXTURE_STDOUT_END")&&log.Contains("FIXTURE_STDERR_END"),"Concurrent output was not drained");
                string spv=Path.Combine(root,"private/spirv/runtime/0123456789abcdef/0123456789abcdef.spv");File.Delete(spv);Assert(!Preparation.Current(root),"Deleted compiled cache did not invalidate first-use receipt");
                File.WriteAllText(Path.Combine(root,"prep-exit.txt"),"3");var cancel=Run(settings,root,"cancel");Assert(cancel.State=="Failed"&&Count(Path.Combine(root,"played.txt"))==2&&!Preparation.Current(root),"Cancelled preparation launched or marked complete");
                File.WriteAllText(Path.Combine(root,"prep-exit.txt"),"1");var fatal=Run(settings,root,"fatal");Assert(fatal.State=="Failed"&&Count(Path.Combine(root,"played.txt"))==2,"Fatal preparation launched game");
                File.WriteAllText(Path.Combine(root,"prep-exit.txt"),"2");var partial=Run(settings,root,"partial");Assert(partial.State=="Ended"&&Count(Path.Combine(root,"played.txt"))==3&&!Preparation.Current(root),"Partial preparation incorrectly remembered or blocked fallback");
                File.WriteAllText(Path.Combine(root,"prep-exit.txt"),"0");Run(settings,root,"repair");Assert(Preparation.Current(root),"Repaired cache not remembered");
                File.AppendAllText(asset,"changed");Assert(!Preparation.Current(root),"Changed asset inventory did not invalidate preparation");
                Run(settings,root,"new-assets");Assert(Preparation.Current(root),"Changed assets not prepared again");
                Assert(Development.Hash(Path.Combine(root,"private/user/save/preserve.dat"))==saveHash,"Launcher modified a save");
                File.WriteAllText(report,"PASS: isolated 5.5.2 defaults, preserved 1.0 input migration, image checksums, safety cap, all input settings, native UI, first-use preparation, cached next launch, deleted-cache/asset invalidation, cancel/fatal/partial routing, output drain and untouched fixture save.\nFixture: "+root);
                return 0;
            } catch(Exception error) {File.WriteAllText(report,"FAIL: "+error+"\nFixture: "+root);return 1;}
        }
    }
}
