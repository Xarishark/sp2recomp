using System;
using System.IO;
using System.Linq;
using System.Threading;
using System.Windows.Forms;
public static class ShaderLaunchFixture {
 [STAThread]
 public static int Main(string[] args) {
  string data=Environment.GetEnvironmentVariable("RECOMPLAUNCHER_DATA");
  Directory.CreateDirectory(data);
  bool compile=args.SequenceEqual(new[]{"--compile-shaders-only"});
  File.AppendAllText(Path.Combine(data,"order.log"),compile?"precompile\n":"game\n");
  if(compile) {
   File.AppendAllText(Path.Combine(data,"preparation-mode.log"),Environment.GetEnvironmentVariable("NX_SHADER_VERIFY")=="1"?"verify\n":"prepare\n");
   Console.WriteLine("SP2_SHADER_PROGRESS\t0\t1\t1\t0\t0\t0\t0\t1\t1\t0\tSynthetic compiler fixture");
   int delay;int.TryParse(Environment.GetEnvironmentVariable("SP2_FIXTURE_PREP_DELAY"),out delay);
   for(int elapsed=0;elapsed<delay;elapsed+=100) {
    string cancel=Environment.GetEnvironmentVariable("NX_SHADER_PREPARATION_CANCEL");
    if(!string.IsNullOrEmpty(cancel)&&File.Exists(cancel))return 3;
    Thread.Sleep(100);
   }
   string cache=Path.Combine(data,"cache","spirv","runtime","0011223344556677");Directory.CreateDirectory(cache);
   File.WriteAllBytes(Path.Combine(cache,"0011223344556677.spv"),new byte[]{3,2,35,7,0,0,1,0,0,0,0,0,1,0,0,0,0,0,0,0});
   File.WriteAllText(Path.Combine(cache,"results.tsv"),"hash\tstatus\tspv_bytes\tresources\n0011223344556677\tok\t20\t\n");
   int code;return int.TryParse(Environment.GetEnvironmentVariable("SP2_FIXTURE_PREP_EXIT"),out code)?code:0;
  }
  File.WriteAllLines(Path.Combine(data,"environment.txt"),new[]{"NX_DATA_ROOT","NX_SHADER_COMPILER_ROOT","RECOMPLAUNCHER_DATA","NX_DISABLE_DYNAMIC_RESOLUTION","NX_SP2_ULTRAWIDE","NX_MEM_LIMIT_GB","NX_LOG","NX_SHADER_PREPARATION_PROGRESS","NX_SHADER_PREPARATION_CANCEL","NX_SHADER_VERIFY"}.Select(k=>k+"="+Environment.GetEnvironmentVariable(k)));
  if(Environment.GetEnvironmentVariable("SP2_FIXTURE_GAME_WINDOW")=="1") {
   int windowDelay;if(!int.TryParse(Environment.GetEnvironmentVariable("SP2_FIXTURE_WINDOW_DELAY"),out windowDelay))windowDelay=700;
   Thread.Sleep(windowDelay);
   using(var window=new Form {Text="Shader startup test fixture - no gameplay",Width=400,Height=200})
   using(var timer=new System.Windows.Forms.Timer {Interval=1500}) {
    window.Shown+=delegate {File.WriteAllText(Path.Combine(data,"fixture-window-opened.txt"),DateTime.UtcNow.ToString("O"));timer.Start();};
    timer.Tick+=delegate {window.Close();};Application.Run(window);
   }
  }
  return args.Length==0?0:91;
 }
}
