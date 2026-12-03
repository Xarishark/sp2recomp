using System;
using System.Diagnostics;
using System.Reflection;
public static class CacheCheckBenchmark {
    public static int Main(string[] args) {
        var type=Assembly.LoadFrom(args[0]).GetType("Sp2Recomp.Launcher.Preparation",true);
        var method=type.GetMethod("CurrentCache",new[]{typeof(string),typeof(string)});
        var watch=Stopwatch.StartNew();bool valid=(bool)method.Invoke(null,new object[]{args[1],"fixture"});watch.Stop();
        if(!valid)throw new Exception("Benchmark cache invalid");
        Console.WriteLine("{\"seconds\":"+watch.Elapsed.TotalSeconds.ToString("F6",System.Globalization.CultureInfo.InvariantCulture)+",\"valid\":true}");return 0;
    }
}
