using System;
using Sp2Recomp.Launcher;
// UI fixture only. No game, compiler, player cache or saved data is opened.
public static class LaunchProgressPreview {
    [STAThread]
    public static int Main(string[] args) {
        using(var progress=new LaunchProgress(args[0])) {
            progress.Update("Verifying shader cache","Checking completed shader files...",12345,29804);
            bool canceled=progress.Token.WaitHandle.WaitOne(120000);
            Console.WriteLine(canceled?"PASS: preview Cancel requested startup cancellation":"PASS: preview closed");
        }
        return 0;
    }
}
