// Windows launcher. Third-party runtimes are obtained on the user's PC.
using System;
using System.IO;
using System.IO.Compression;
using System.Reflection;
using System.Diagnostics;
using System.Security.Cryptography;
using System.Net;
using System.Windows.Forms;
using System.Drawing;
using System.Threading.Tasks;

class Builder {
    const string Python = "https://www.python.org/ftp/python/3.13.17/amd64/";
    const string Wheels = "https://files.pythonhosted.org/packages/";
    static readonly string[,] Packages = {
        {Python+"core.msi", "592af28b25b8142111b3600c82792f778ffb522b12768170a205fb90e40c72e8"},
        {Python+"exe.msi", "985e3ce8b3f0a432fdadfa5aacac506635816c5d24a36fd6222b9e390da279d5"},
        {Python+"lib.msi", "7d047ae8b57857e33c3827fe77b052297e61bdab6b3fd4fecd343c3c30e3a8ff"},
        {Python+"tcltk.msi", "ae3e5f9dd998b36d14655cd3444d0af906c1849c60aee40994eeb1e460a3cabf"},
        {Wheels+"a6/9b/7a58e61d62be561da3a356fe2384d4059a6345fc130e23ef1c36a5b81d24/pillow-12.3.0-cp313-cp313-win_amd64.whl","1cca606cd25738df4ed873d5ad46bbdb3d83b5cbca291f6b4ff13a4df6b0bbe8"},
        {Wheels+"54/16/12b82f791c7f50ddec566873d5bdd245baa1491bac11d15ffb98aecc8f8b/pefile-2024.8.26-py3-none-any.whl","76f8b485dcd3b1bb8166f1128d395fa3d87af26360c2358fb75b80019b957c6f"},
        {Wheels+"0c/dd/95557c0e3bad0e8ba10c0f17d9deffb139b106eda528a744e544799cbbfb/pycdlib-1.14.0-py2.py3-none-any.whl","a905827335f0066af3fd416c5cf9b1f29dffaf4d0914b714555213d1809f38d4"}
    };
    static readonly string Name = Path.GetFileNameWithoutExtension(Application.ExecutablePath);
    static readonly string Cache = Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData),
        "LocalBuildTools", "py31317-v1");
    static readonly string Work = Path.Combine(Path.GetTempPath(), "LocalBuild-" + Guid.NewGuid().ToString("N"));

    static int Run(string exe, string args, string cwd) {
        var info = new ProcessStartInfo(exe, args);
        info.WorkingDirectory = cwd;
        info.UseShellExecute = false;
        info.CreateNoWindow = true;
        foreach (var key in new[]{"PYTHONHOME","PYTHONPATH","TCL_LIBRARY","TK_LIBRARY","PYTHONSTARTUP"})
            info.EnvironmentVariables.Remove(key);
        info.EnvironmentVariables["PYTHONNOUSERSITE"]="1";
        info.EnvironmentVariables["PYTHONDONTWRITEBYTECODE"]="1";
        using (var child=Process.Start(info)) {
            child.WaitForExit();
            return child.ExitCode;
        }
    }

    static void Check(string root) {
        if (Run(Path.Combine(root,"python.exe"),
            "-I -B -c \"import tkinter,PIL.ImageTk,pefile,pycdlib,ssl,lzma; tkinter.Tcl().eval('info patchlevel')\"",root)!=0)
            throw new Exception("Runtime check failed in "+root+". Check the folder or rename it and retry.");
    }

    static void Prepare(Action<string> notify) {
        string basePath=Path.GetDirectoryName(Cache);
        string root=Path.Combine(basePath,Guid.NewGuid().ToString("N"));
        Directory.CreateDirectory(root);
        try {
            ServicePointManager.SecurityProtocol=SecurityProtocolType.Tls12;
            for (int i=0;i<Packages.GetLength(0);i++) {
                string url=Packages[i,0], file=Path.GetFileName(url);
                string local=Path.Combine(Work,file);
                notify("Preparing Python   "+(i+1)+" / 7\n\n"+file);
                using (var web=new WebClient()) web.DownloadFile(url,local);
                using (var sha=SHA256.Create())
                using (var stream=File.OpenRead(local))
                    if (BitConverter.ToString(sha.ComputeHash(stream)).Replace("-","").ToLowerInvariant()!=Packages[i,1])
                        throw new Exception("SHA-256 mismatch for "+file);
                if (file.EndsWith(".msi")) {
                    int rc=Run(Path.Combine(Environment.SystemDirectory,"msiexec.exe"),
                        "/a \""+local+"\" /qn /norestart TARGETDIR=\""+root+"\"",Work);
                    if (rc!=0) throw new Exception("Cannot extract "+file+" (Windows Installer "+rc+").");
                } else {
                    ZipFile.ExtractToDirectory(local,Path.Combine(root,"Lib","site-packages"));
                }
            }
            Check(root);
            Directory.Move(root,Cache);
        } finally {
            if (Directory.Exists(root)) Directory.Delete(root,true);
        }
    }

    static bool AcceptSetup() {
        using (var f=new Form())
        using (var reader=new StreamReader(Assembly.GetExecutingAssembly().GetManifestResourceStream("notice.txt"))) {
            bool fire=reader.ReadLine()=="fenix86";
            f.Text=fire?"Fenix86 Builder":"wyseDOS Builder";
            f.BackColor=ColorTranslator.FromHtml(fire?"#291a14":"#142846");
            f.ForeColor=ColorTranslator.FromHtml(fire?"#ffecd2":"#f2f7ff");
            var accent=ColorTranslator.FromHtml(fire?"#ff921e":"#5accff");
            f.Font=new Font("Segoe UI",10);
            f.StartPosition=FormStartPosition.CenterScreen;
            f.ClientSize=new Size(680,566);
            f.FormBorderStyle=FormBorderStyle.FixedDialog;
            f.MaximizeBox=false;
            f.Controls.Add(new Label {Left=24,Top=18,Width=630,Height=42,Font=new Font("Segoe UI",18,FontStyle.Bold),Text="Disclaimer",ForeColor=accent});
            f.Controls.Add(new TextBox {Left=24,Top=72,Width=632,Height=278,ReadOnly=true,Multiline=true,ScrollBars=ScrollBars.Vertical,
                BackColor=f.BackColor,ForeColor=f.ForeColor,Text=reader.ReadToEnd().Replace("\n","\r\n")});
            f.Controls.Add(new Label {Left=24,Top=366,Width=632,Height=80,Text="First launch requires a private copy of Python 3.13, Tcl/Tk, Pillow, pefile and pycdlib from python.org and PyPI (about 20 MB). Files are verified before extraction. Your system Python and PATH stay unchanged."});
            var agree=new CheckBox {Left=24,Top=451,Width=630,Height=35,Text="I accept the risks and agree to download the runtime."};
            var next=new Button {Left=464,Top=505,Width=190,Height=40,Text="Download and continue",Enabled=false,BackColor=accent,ForeColor=Color.Black,FlatStyle=FlatStyle.Flat,DialogResult=DialogResult.OK};
            agree.CheckedChanged+=delegate{next.Enabled=agree.Checked;};
            var licenses=new Button {Left=24,Top=505,Width=130,Height=40,Text="Licenses",FlatStyle=FlatStyle.Flat};
            licenses.Click+=delegate {
                using(var info=new Form {Text="Licenses and notices",Width=780,Height=580,StartPosition=FormStartPosition.CenterParent})
                using(var docs=new StreamReader(Assembly.GetExecutingAssembly().GetManifestResourceStream("licenses.txt"))) {
                    info.Controls.Add(new TextBox {Dock=DockStyle.Fill,Multiline=true,ReadOnly=true,ScrollBars=ScrollBars.Vertical,
                        BackColor=f.BackColor,ForeColor=f.ForeColor,Font=f.Font,Text=docs.ReadToEnd().Replace("\r\n","\n").Replace("\n","\r\n")});
                    info.ShowDialog(f);
                }
            };
            f.Controls.Add(licenses);
            f.Controls.Add(agree);
            f.Controls.Add(next);
            return f.ShowDialog()==DialogResult.OK && agree.Checked;
        }
    }

    [STAThread]
    static int Main(string[] args) {
        bool unattended=args.Length==1 && args[0]=="--prepare-runtime";
        Application.EnableVisualStyles();
        try {
            if (!Environment.Is64BitOperatingSystem) throw new Exception("Windows x64 is required.");
            Directory.CreateDirectory(Work);
            if (!Directory.Exists(Cache)) {
                if (unattended) Prepare(delegate(string text){Console.WriteLine(text);});
                else {
                    if (!AcceptSetup()) return 0;
                    using (var dialog=new Form()) {
                        dialog.Text=Name;
                        dialog.ClientSize=new Size(520,115);
                        dialog.StartPosition=FormStartPosition.CenterScreen;
                        dialog.ControlBox=false;
                        var label=new Label { Dock=DockStyle.Fill,Padding=new Padding(18),Font=new Font("Segoe UI",10) };
                        dialog.Controls.Add(label);
                        dialog.Controls.Add(new ProgressBar {Dock=DockStyle.Bottom,Style=ProgressBarStyle.Marquee});
                        Exception failure=null;
                        dialog.Shown+=async delegate {
                            try { await Task.Run(()=>Prepare(s=>dialog.Invoke(new Action(()=>label.Text=s)))); }
                            catch(Exception ex){ failure=ex; }
                            dialog.Close();
                        };
                        dialog.ShowDialog();
                        if (failure!=null) throw failure;
                    }
                }
            }
            Check(Cache);
            if (unattended) return 0;
            string project=Path.Combine(Work,"project");
            using (var stream=Assembly.GetExecutingAssembly().GetManifestResourceStream("project.zip"))
            using (var zip=new ZipArchive(stream,ZipArchiveMode.Read)) zip.ExtractToDirectory(project);
            if (Run(Path.Combine(Cache,"python.exe"),"-B build_gui.py",project)!=0)
                throw new Exception("Unable to run the wizard. See BUILD.md for the source launcher.");
            return 0;
        } catch (Exception ex) {
            if (unattended) File.WriteAllText(Path.Combine(Path.GetTempPath(),Name+"-error.txt"),ex.ToString());
            else MessageBox.Show(ex.Message, Name, MessageBoxButtons.OK, MessageBoxIcon.Error);
            return 1;
        } finally {
            try { if (Directory.Exists(Work)) Directory.Delete(Work,true); }
            catch (IOException) { }
            catch (UnauthorizedAccessException) { }
        }
    }
}
