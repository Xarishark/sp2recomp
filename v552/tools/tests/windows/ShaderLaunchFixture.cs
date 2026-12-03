using System;
using System.IO;
using System.Linq;
public static class ShaderLaunchFixture {
 public static int Main(string[] args) {
  string data=Environment.GetEnvironmentVariable("RECOMPLAUNCHER_DATA");
  Directory.CreateDirectory(data);
  bool compile=args.SequenceEqual(new[]{"--compile-shaders-only"});
  File.AppendAllText(Path.Combine(data,"order.log"),compile?"precompile\n":"game\n");
  if(compile) {
   string cache=Path.Combine(data,"cache","spirv","runtime","0011223344556677");Directory.CreateDirectory(cache);
   File.WriteAllBytes(Path.Combine(cache,"0011223344556677.spv"),new byte[]{3,2,35,7,0,0,1,0,0,0,0,0,1,0,0,0,0,0,0,0});
   File.WriteAllText(Path.Combine(cache,"results.tsv"),"hash\tstatus\tspv_bytes\tresources\n0011223344556677\tok\t20\t\n");
   int code;return int.TryParse(Environment.GetEnvironmentVariable("SP2_FIXTURE_PREP_EXIT"),out code)?code:0;
  }
  File.WriteAllLines(Path.Combine(data,"environment.txt"),new[]{"NX_DATA_ROOT","NX_SHADER_COMPILER_ROOT","RECOMPLAUNCHER_DATA","NX_DISABLE_DYNAMIC_RESOLUTION","NX_SP2_ULTRAWIDE","NX_MEM_LIMIT_GB","NX_LOG"}.Select(k=>k+"="+Environment.GetEnvironmentVariable(k)));
  return args.Length==0?0:91;
 }
}