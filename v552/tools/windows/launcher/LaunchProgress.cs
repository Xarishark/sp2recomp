using System;
using System.Diagnostics;
using System.Globalization;
using System.IO;
using System.Threading;
using System.Windows.Forms;

namespace Sp2Recomp.Launcher {
    // One responsive window for the whole portable launch. Work and file I/O
    // stay on the caller; the UI has its own STA message loop.
    public sealed class LaunchProgress : IDisposable {
        readonly object sync=new object();
        readonly CancellationTokenSource cancellation=new CancellationTokenSource();
        readonly Stopwatch elapsed=Stopwatch.StartNew(), throttle=Stopwatch.StartNew();
        readonly ManualResetEvent initialized=new ManualResetEvent(false);
        readonly string logPath;
        readonly bool verifyOnly;
        readonly Thread thread;
        Form form;
        Exception uiError;
        string phase="Checking game files",detail="Please wait...",lastLogged="";
        long done,total;
        bool closing;
        public CancellationToken Token {get{return cancellation.Token;}}
        public LaunchProgress(string data):this(data,false){}
        public LaunchProgress(string data,bool verify) {
            verifyOnly=verify;
            Directory.CreateDirectory(Path.Combine(data,"logs"));
            logPath=Path.Combine(data,"logs","launch-progress.log");
            File.WriteAllText(logPath,"");
            // Console/automation users can keep the same status log without UI.
            if(Environment.GetEnvironmentVariable("SP2_LAUNCH_PROGRESS")=="0")return;
            thread=new Thread(Show);thread.IsBackground=true;thread.SetApartmentState(ApartmentState.STA);thread.Start();
            if(!initialized.WaitOne(10000))throw new IOException("Could not open launch progress.");
            if(uiError!=null)throw new IOException("Could not open launch progress.",uiError);
        }
        void Show() {
            try {
                Application.EnableVisualStyles();
                using(var window=new Form {Text=verifyOnly?"Splatoon 2 - Verify / Repair shaders":"Splatoon 2 - Starting game",Width=730,Height=350,StartPosition=FormStartPosition.CenterScreen,FormBorderStyle=FormBorderStyle.FixedDialog,MaximizeBox=false})
                using(var title=new Label {Left=24,Top=23,Width=670,Height=30,Font=new System.Drawing.Font("Segoe UI",13,System.Drawing.FontStyle.Bold)})
                using(var text=new Label {Left=24,Top=68,Width=670,Height=100})
                using(var bar=new ProgressBar {Left=24,Top=176,Width=670,Height=22,Style=ProgressBarStyle.Marquee})
                using(var clock=new Label {Left=24,Top=218,Width=450,Height=35})
                using(var button=new Button {Text="Cancel",Left=540,Top=224,Width=154,Height=34})
                using(var timer=new System.Windows.Forms.Timer {Interval=150}) {
                    window.Font=new System.Drawing.Font("Segoe UI",10);
                    window.Controls.AddRange(new Control[]{title,text,bar,clock,button});
                    button.Click+=delegate {RequestCancel();};
                    window.FormClosing+=delegate(object s,FormClosingEventArgs e){lock(sync){if(!closing){e.Cancel=true;RequestCancel();}}};
                    Action refresh=delegate {
                        lock(sync) {
                            title.Text=cancellation.IsCancellationRequested?"Canceling launch...":phase;
                            text.Text=detail+(total>0?"\n\n"+done.ToString("N0")+" / "+total.ToString("N0")+" checked":"");
                            clock.Text="Elapsed: "+elapsed.Elapsed.ToString(@"hh\:mm\:ss");
                            button.Enabled=!cancellation.IsCancellationRequested;
                            bar.Style=total>0?ProgressBarStyle.Continuous:ProgressBarStyle.Marquee;
                            if(total>0)bar.Value=(int)Math.Max(0,Math.Min(100,done*100.0/total));
                        }
                    };
                    form=window;refresh();timer.Tick+=delegate {refresh();};
                    window.Shown+=delegate {initialized.Set();};timer.Start();Application.Run(window);
                }
            }catch(Exception e){uiError=e;initialized.Set();}
        }
        public void RequestCancel(){cancellation.Cancel();}
        public void Update(string next,string message,long completed=0,long count=0) {
            lock(sync) {
                phase=next;detail=message;done=completed;total=count;
                string status=next+"\t"+completed+"\t"+count+"\t"+message.Replace('\r',' ').Replace('\n',' ');
                if(next!=lastLogged||throttle.ElapsedMilliseconds>=250||count>0&&completed==count) {
                    // A diagnostic write must not throw on the redirected-output
                    // thread and strand the owned precompiler without its UI.
                    try {File.AppendAllText(logPath,elapsed.Elapsed.TotalSeconds.ToString("F2",CultureInfo.InvariantCulture)+"\t"+status+Environment.NewLine);}
                    catch(IOException){}catch(UnauthorizedAccessException){}
                    lastLogged=next;throttle.Restart();
                }
            }
        }
        public bool NativeLine(string line) {
            if(!line.StartsWith("SP2_SHADER_PROGRESS\t",StringComparison.Ordinal))return false;
            var p=line.Split(new[]{'\t'},13);ulong scanned,files,unique,cached,built,failed,errors;uint active,workers,queued;
            if(p.Length!=12||!ulong.TryParse(p[1],out scanned)||!ulong.TryParse(p[2],out files)||!ulong.TryParse(p[3],out unique)||!ulong.TryParse(p[4],out cached)||!ulong.TryParse(p[5],out built)||!ulong.TryParse(p[6],out failed)||!ulong.TryParse(p[7],out errors)||!uint.TryParse(p[8],out active)||!uint.TryParse(p[9],out workers)||!uint.TryParse(p[10],out queued))return true;
            Update(verifyOnly?"Verifying / Repairing shaders":"Preparing shaders","Assets: "+scanned+" / "+files+"   Shaders: "+unique+"   Cached: "+cached+"\nBuilt: "+built+"   Failed: "+failed+"   Asset errors: "+errors+"\nCompiling: "+active+" / "+workers+"   Queued: "+queued+"\n"+p[11]);return true;
        }
        public void Ready() {Update("Game window opened","Launch complete.");Close();}
        void Close() {
            lock(sync){closing=true;}
            var window=form;
            if(window!=null&&!window.IsDisposed)try{window.BeginInvoke((Action)delegate{window.Close();});}catch(InvalidOperationException){}
            if(thread!=null&&thread.IsAlive)thread.Join(5000);
        }
        public void Dispose(){Close();initialized.Dispose();cancellation.Dispose();}
    }
}
