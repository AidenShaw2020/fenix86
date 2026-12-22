// Optional, explicitly requested USB writer. The builder itself stays unprivileged.
using System;
using System.IO;
using System.Linq;
using System.ComponentModel;
using System.Collections.Generic;
using System.Management;
using System.Runtime.InteropServices;
using System.Security.Cryptography;
using System.Threading.Tasks;
using System.Windows.Forms;
using Microsoft.Win32.SafeHandles;

class UsbWriter {
    [DllImport("kernel32.dll",CharSet=CharSet.Unicode,SetLastError=true)]
    static extern SafeFileHandle CreateFile(string path,uint access,uint share,IntPtr security,uint mode,uint attrs,IntPtr template);
    [DllImport("kernel32.dll",SetLastError=true)]
    static extern bool DeviceIoControl(SafeFileHandle h,uint op,IntPtr i,uint n,byte[] buf,uint size,out uint used,IntPtr p);
    static SafeFileHandle Open(string path) {
        var h=CreateFile(path,0xc0000000,3,IntPtr.Zero,3,0x80000000,IntPtr.Zero);
        if(h.IsInvalid) throw new Win32Exception();
        return h;
    }
    static void Control(SafeFileHandle h,uint op,byte[] buf) {
        uint used;
        if(!DeviceIoControl(h,op,IntPtr.Zero,0,buf,(uint)buf.Length,out used,IntPtr.Zero))throw new Win32Exception();
        if(used<buf.Length)throw new IOException("Incomplete device information.");
    }
    static int Number(SafeFileHandle h) {
        byte[] b=new byte[12];Control(h,0x2d1080,b);
        if(BitConverter.ToInt32(b,0)!=7)throw new IOException("Not a disk.");
        return BitConverter.ToInt32(b,4);
    }
    class Disk {
        public int Id;
        public string Label,Fingerprint;
        public long Size;
        public List<string> Volumes=new List<string>();
        public override string ToString(){return Label;}
    }
    static IEnumerable<ManagementObject> Query(string q) {
        using(var s=new ManagementObjectSearcher(@"root\Microsoft\Windows\Storage",q))
        using(var data=s.Get())foreach(ManagementObject x in data)yield return x;
    }
    static IEnumerable<Disk> Targets(long size) {
        foreach(var x in Query("SELECT * FROM MSFT_Disk WHERE BusType=7")) {
            if(!false.Equals(x["IsBoot"])||!false.Equals(x["IsSystem"])||!false.Equals(x["IsReadOnly"])||
               !false.Equals(x["IsOffline"])||Convert.ToInt32(x["LogicalSectorSize"])!=512||
               x["Number"]==null||x["Size"]==null||x["NumberOfPartitions"]==null) continue;
            var d=new Disk{Id=Convert.ToInt32(x["Number"]),Size=Convert.ToInt64(x["Size"])};
            if(d.Size<size||d.Id<0||String.IsNullOrWhiteSpace(x["Path"] as string))continue;
            using(var drives=new ManagementObjectSearcher("SELECT Capabilities FROM Win32_DiskDrive WHERE Index="+d.Id))
            using(var result=drives.Get()){
                if(!result.Cast<ManagementObject>().Any(z=>(z["Capabilities"] as ushort[] ?? new ushort[0]).Contains((ushort)7)))continue;
            }
            d.Fingerprint=x["Path"]+"|"+x["UniqueId"]+"|"+x["SerialNumber"]+"|"+d.Size;
            var letters="";int parts=0;bool valid=true;
            foreach(var p in Query("SELECT * FROM MSFT_Partition WHERE DiskNumber="+d.Id)) {
                parts++;
                if(!false.Equals(p["IsBoot"])||!false.Equals(p["IsSystem"]))valid=false;
                var paths=p["AccessPaths"] as string[] ?? new string[0];
                var v=paths.FirstOrDefault(z=>z.StartsWith(@"\\?\Volume{",StringComparison.OrdinalIgnoreCase));
                if(v!=null)d.Volumes.Add(v.TrimEnd('\\'));
                else valid=false;
                foreach(var path in paths)if(path.Length==3 && path[1]==':')letters+=path.Substring(0,2)+" ";
                d.Fingerprint+="|"+p["Offset"]+"|"+p["Size"]+"|"+v;
            }
            if(!valid||parts!=Convert.ToInt32(x["NumberOfPartitions"]))continue;
            d.Label=String.Format("Disk {0}    {1}    {2:N2} GiB    {3}",d.Id,x["FriendlyName"],d.Size/1073741824.0,letters);
            yield return d;
        }
    }
    static byte[] Hash(Stream s,long count,Action<int> show) {
        using(var sha=SHA256.Create()){
            byte[] buf=new byte[1024*1024];s.Position=0;long left=count;
            while(left>0){
                int n=s.Read(buf,0,(int)Math.Min(buf.Length,left));
                if(n==0)throw new EndOfStreamException();
                sha.TransformBlock(buf,0,n,buf,0);left-=n;
                show(50+(int)(50*(count-left)/count));
            }
            sha.TransformFinalBlock(buf,0,0);
            return sha.Hash;
        }
    }
    public static void CopyVerified(FileStream input,FileStream target,Action<int> show){
        long size=input.Length;
        if(size<512||size%512!=0)throw new InvalidDataException("Invalid sector alignment.");
        var digest=Hash(input,size,x=>{});
        input.Position=target.Position=0;

        byte[] b=new byte[1024*1024];
        while(input.Position<size){
            int n=input.Read(b,0,(int)Math.Min(size-input.Position,b.Length));
            if(n<=0)throw new EndOfStreamException();
            target.Write(b,0,n);show((int)(50*input.Position/size));
        }
        target.Flush(true);
        if(!digest.SequenceEqual(Hash(target,size,show)))throw new IOException("Readback checksum mismatch.");
    }
    static void Write(string image,Disk selection,long size,Action<int> show){
        using(var src=new FileStream(image,FileMode.Open,FileAccess.Read,FileShare.Read)){
            if(src.Length!=size || src.Seek(510,SeekOrigin.Begin)!=510 || src.ReadByte()!=85 || src.ReadByte()!=170)throw new IOException("Image size changed.");
            if(new DriveInfo(Path.GetPathRoot(image)).DriveType!=DriveType.Fixed)throw new IOException("Build on a local fixed drive first.");
            using(var h=Open(@"\\.\PhysicalDrive"+selection.Id)){
                var match=Targets(size).SingleOrDefault(d=>d.Id==selection.Id && d.Fingerprint==selection.Fingerprint);
                if(match==null||Number(h)!=selection.Id)throw new IOException("USB device changed. Select it again.");
                var locks=new List<SafeFileHandle>();
                try {
                    foreach(var v in match.Volumes){
                        var vol=Open(v);locks.Add(vol);
                        if(Number(vol)!=match.Id)throw new IOException("Volume changed.");
                        Control(vol,0x90018,new byte[0]); // FSCTL_LOCK_VOLUME
                    }
                    foreach(var v in locks)Control(v,0x90020,new byte[0]); // FSCTL_DISMOUNT_VOLUME
                    using(var io=new FileStream(h,FileAccess.ReadWrite,4096,false))CopyVerified(src,io,show);
                } finally {foreach(var v in locks)v.Dispose();}
            }
        }
    }
    static string Token(Disk disk) {
        using(var sha=SHA256.Create())
            return BitConverter.ToString(sha.ComputeHash(System.Text.Encoding.UTF8.GetBytes(disk.Id+"|"+disk.Fingerprint))).Replace("-","");
    }
    [STAThread] static int Main(string[] args) {
        try {
            if(args.Length==2 && args[0]=="--list"){
                long min=Int64.Parse(args[1]);
                foreach(var d in Targets(min))Console.WriteLine(Token(d)+" "+Convert.ToBase64String(System.Text.Encoding.UTF8.GetBytes(d.Label)));
                return 0;
            }
            if(args.Length!=3 || !System.Text.RegularExpressions.Regex.IsMatch(args[2],"^[0-9A-F]{64}$"))return 2;
            var image=new FileInfo(args[1]);
            if(image.Extension.ToLowerInvariant()!=".img"||image.Length<512||image.Length%512!=0)
                throw new InvalidDataException("Invalid image.");
            var disk=Targets(image.Length).SingleOrDefault(d=>Token(d)==args[2]);
            if(disk==null)throw new IOException("USB disk changed. Refresh the list.");
            if(args[0]=="--write"){
                var start=new System.Diagnostics.ProcessStartInfo(Application.ExecutablePath,
                    "--elevated \""+image.FullName+"\" "+args[2]){UseShellExecute=true,Verb="runas"};
                using(var child=System.Diagnostics.Process.Start(start)){
                    child.WaitForExit();
                    return child.ExitCode;
                }
            }
            if(args[0]!="--elevated")return 2;
            Application.EnableVisualStyles();
            if(MessageBox.Show("Erase ALL data on this disk?\n\n"+disk+"\n\nWrite "+image.Name+"?", "Confirm USB erase",MessageBoxButtons.YesNo,MessageBoxIcon.Warning,MessageBoxDefaultButton.Button2)!=DialogResult.Yes)return 3;
            Write(image.FullName,disk,image.Length,n=>{});
            return 0;
        }catch(Win32Exception ex){
            if(ex.NativeErrorCode==1223)return 3;
            if(args.Length>0 && args[0]=="--elevated")MessageBox.Show(ex.Message,"USB writer");
            return 1;
        }catch(Exception ex){
            if(args.Length>0 && args[0]=="--elevated")MessageBox.Show(ex.Message,"USB writer");
            return 1;
        }
    }
}
