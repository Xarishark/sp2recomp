using System;
using System.Diagnostics;
using System.IO;
using System.Linq;
using System.Threading.Tasks;
using System.Windows;
using System.Windows.Controls;
using Forms = System.Windows.Forms;

namespace Sp2Recomp.Launcher {
    sealed class HactoolPage {
        readonly Window window;
        readonly bool preview;
        HactoolImport running;
        bool closed;
        string output;
        T C<T>(string name) where T:FrameworkElement { return (T)window.FindName(name); }
        public HactoolPage(Window parent, bool previewMode) {
            window=parent;preview=previewMode;
            var saved=preview ? new HactoolSettings() : HactoolSettings.Load();
            string bundled=Path.Combine(AppDomain.CurrentDomain.BaseDirectory,"tools","hactool.exe");
            if(!preview&&string.IsNullOrWhiteSpace(saved.Tool)&&File.Exists(bundled))saved.Tool=bundled;
            C<TextBox>("ImportTool").Text=saved.Tool;
            C<TextBox>("ImportKeys").Text=saved.Keys;
            C<TextBox>("ImportTitleKeys").Text=saved.TitleKeys;
            C<TextBox>("ImportBase").Text=saved.BaseGame;
            C<TextBox>("ImportUpdate").Text=saved.Update;
            C<TextBox>("ImportDlc").Text=string.Join(" | ",saved.Dlc??new string[0]);
            C<TextBox>("ImportOutput").Text=saved.Output;
            foreach(string name in new[]{"Tool","Keys","TitleKeys","Base","Update","Dlc","Output"}) {
                string field=name;
                C<Button>("BrowseImport"+name).Click+=delegate { Browse(field); };
            }
            C<Button>("ExtractControl").Click+=delegate { Start(); };
            C<Button>("CancelExtractionControl").Click+=delegate { if(running!=null){running.Cancel();Status("Canceling extraction…");} };
            C<Button>("OpenExtractionControl").Click+=delegate { if(output!=null)try{Process.Start(new ProcessStartInfo(output){UseShellExecute=true});}catch(Exception e){Status(e.Message);} };
        }
        void Status(string text) { if(!closed)C<TextBlock>("ImportStatus").Text=HactoolImport.Redact(text); }
        void Browse(string name) {
            if(preview)return;
            if(name=="Output") {
                using(var dialog=new Forms.FolderBrowserDialog {Description="Choose a parent folder for a new extraction"}) {
                    if(dialog.ShowDialog()==Forms.DialogResult.OK)C<TextBox>("ImportOutput").Text=dialog.SelectedPath;
                }
            } else {
                var dialog=new Microsoft.Win32.OpenFileDialog {Title="Choose "+name,Multiselect=name=="Dlc",CheckFileExists=true,
                    Filter=name=="Tool"?"Native hactool (hactool.exe)|hactool.exe":name.Contains("Keys")?"Keys files (*.keys)|*.keys":"Switch archives (*.nsp;*.xci;*.nca)|*.nsp;*.xci;*.nca"};
                if(dialog.ShowDialog(window)==true)C<TextBox>("Import"+name).Text=name=="Dlc"?string.Join(" | ",dialog.FileNames):dialog.FileName;
            }
        }
        async void Start() {
            if(preview||running!=null)return;
            try {
                var options=new HactoolSettings {Tool=C<TextBox>("ImportTool").Text.Trim(),Keys=C<TextBox>("ImportKeys").Text.Trim(),
                    TitleKeys=C<TextBox>("ImportTitleKeys").Text.Trim(),BaseGame=C<TextBox>("ImportBase").Text.Trim(),Update=C<TextBox>("ImportUpdate").Text.Trim(),
                    Dlc=C<TextBox>("ImportDlc").Text.Split(new[]{" | "},StringSplitOptions.RemoveEmptyEntries),Output=C<TextBox>("ImportOutput").Text.Trim()};
                HactoolImport.Validate(options);Storage.Write(HactoolSettings.PathName,options);
                running=new HactoolImport(delegate(string text){window.Dispatcher.BeginInvoke(new Action(delegate{Status(text);}));});
                C<StackPanel>("ImportFields").IsEnabled=false;C<Button>("ExtractControl").IsEnabled=false;
                C<Button>("CancelExtractionControl").IsEnabled=true;C<Button>("OpenExtractionControl").IsEnabled=false;
                C<ProgressBar>("ImportProgress").IsIndeterminate=true;C<ProgressBar>("ImportProgress").Visibility=Visibility.Visible;
                var job=running;output=await Task.Run(()=>job.Execute(options));
                Status("Complete. Extracted files: "+output);if(!closed)C<Button>("OpenExtractionControl").IsEnabled=true;
            } catch(Exception e) {Status(e.Message);}
            finally {running=null;if(!closed){C<StackPanel>("ImportFields").IsEnabled=true;C<Button>("ExtractControl").IsEnabled=true;C<Button>("CancelExtractionControl").IsEnabled=false;C<ProgressBar>("ImportProgress").Visibility=Visibility.Collapsed;}}
        }
        public void Close() {closed=true;if(running!=null)running.Cancel();}
    }
}
