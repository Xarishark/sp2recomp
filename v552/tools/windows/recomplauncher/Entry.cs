using System;
using System.IO;
using System.Windows;
using System.Runtime.CompilerServices;
using Sp2Recomp.Launcher;

namespace Sp2Recomp.SeparateLauncher {
    // Compiles the existing implementation into a separate program. It never
    // starts, rewrites, or redirects the original launcher executable.
    public static class Entry {
        [STAThread]
        public static int Main(string[] args) {
            if(args.Length==0) {
                try {
                    string data=Environment.GetEnvironmentVariable("RECOMPLAUNCHER_DATA");
                    if(string.IsNullOrWhiteSpace(data))data=Path.Combine(AppDomain.CurrentDomain.BaseDirectory,"recompdata");
                    data=Path.GetFullPath(data);
                    Environment.SetEnvironmentVariable("RECOMPLAUNCHER_DATA",data);
                    Directory.CreateDirectory(data);Development.Plain(data);
                    InitializePreferences(data);
                }catch(Exception e) {Console.Error.WriteLine(e.Message);MessageBox.Show(e.Message,"Separate RecompLauncher setup",MessageBoxButton.OK,MessageBoxImage.Error);return 1;}
            }
            return Program.Main(args);
        }
        // Storage uses beforefieldinit. Keep its first field access in a method
        // JIT-compiled only after Main has established this edition's data root.
        [MethodImpl(MethodImplOptions.NoInlining)]
        static void InitializePreferences(string data) {
            string expected=Path.Combine(data,"launcher","settings.xml");
            if(!Path.GetFullPath(Storage.SettingsPath).Equals(expected,StringComparison.OrdinalIgnoreCase))throw new IOException("The separate launcher settings path could not be isolated.");
            if(!File.Exists(expected))Storage.Write(expected,new Settings {GameDirectory=AppDomain.CurrentDomain.BaseDirectory,Executable="sp2-v552.exe",FixedResolution=true,Ultrawide=false});
        }
    }
}
