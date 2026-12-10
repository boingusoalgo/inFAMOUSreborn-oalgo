using System;
using System.Collections;
using System.Runtime.InteropServices;
using System.Text;

namespace BenchNative {
  // Starts a process whose first window is shown without taking the focus (SW_SHOWNOACTIVATE),
  // and switches Windows' background throttling off for a process.
  public static class Launch {
    [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Unicode)]
    struct STARTUPINFO {
      public int cb; public string lpReserved, lpDesktop, lpTitle;
      public int dwX, dwY, dwXSize, dwYSize, dwXCountChars, dwYCountChars, dwFillAttribute, dwFlags;
      public short wShowWindow, cbReserved2; public IntPtr lpReserved2, hStdInput, hStdOutput, hStdError;
    }
    [StructLayout(LayoutKind.Sequential)]
    struct PROCESS_INFORMATION { public IntPtr hProcess, hThread; public int dwProcessId, dwThreadId; }
    [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    static extern bool CreateProcessW(string app, StringBuilder cmd, IntPtr pa, IntPtr ta, bool inherit, uint flags,
                                      string env, string cwd, ref STARTUPINFO si, out PROCESS_INFORMATION pi);
    [DllImport("kernel32.dll")] static extern bool CloseHandle(IntPtr h);
    [DllImport("kernel32.dll")] static extern IntPtr OpenProcess(uint access, bool inherit, int pid);
    [DllImport("kernel32.dll")] static extern bool SetProcessInformation(IntPtr h, int cls, ref PPTS info, int size);
    [StructLayout(LayoutKind.Sequential)] struct PPTS { public uint Version, ControlMask, StateMask; }

    // cmdLine is the whole command line; env maps every variable the child gets.
    [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    static extern IntPtr CreateFileW(string name, uint access, uint share, ref SECATTR sa, uint disp, uint flags, IntPtr tmpl);
    [StructLayout(LayoutKind.Sequential)] struct SECATTR { public int nLength; public IntPtr lpSecurityDescriptor; public bool bInheritHandle; }
    static IntPtr OpenLog(string path) {
      var sa = new SECATTR(); sa.nLength = Marshal.SizeOf(typeof(SECATTR)); sa.bInheritHandle = true;
      // GENERIC_WRITE, share read/write/delete (the runner reads the log while the game writes it), CREATE_ALWAYS
      IntPtr h = CreateFileW(path, 0x40000000, 0x7, ref sa, 2, 0x80, IntPtr.Zero);
      if (h == new IntPtr(-1)) throw new System.ComponentModel.Win32Exception(Marshal.GetLastWin32Error());
      return h;
    }

    // cmdLine is the whole command line (program first); env maps every variable the child gets;
    // stdout and stderr go to the two files.
    public static int Start(string cmdLine, IDictionary env, string cwd, bool noActivate, string outPath, string errPath) {
      var keys = new ArrayList(env.Keys); keys.Sort(StringComparer.OrdinalIgnoreCase);
      var sb = new StringBuilder();
      foreach (object k in keys) sb.Append((string)k).Append('=').Append((string)env[k]).Append('\0');
      sb.Append('\0');
      var si = new STARTUPINFO(); si.cb = Marshal.SizeOf(typeof(STARTUPINFO));
      if (noActivate) { si.dwFlags = 0x1; si.wShowWindow = 4; }   // STARTF_USESHOWWINDOW, SW_SHOWNOACTIVATE
      IntPtr o = OpenLog(outPath), e = OpenLog(errPath);
      si.dwFlags |= 0x100; si.hStdOutput = o; si.hStdError = e; si.hStdInput = IntPtr.Zero;   // STARTF_USESTDHANDLES
      PROCESS_INFORMATION pi;
      // CREATE_UNICODE_ENVIRONMENT | CREATE_NO_WINDOW (no console window)
      bool ok = CreateProcessW(null, new StringBuilder(cmdLine), IntPtr.Zero, IntPtr.Zero, true, 0x400 | 0x08000000, sb.ToString(), cwd, ref si, out pi);
      int err = Marshal.GetLastWin32Error();
      CloseHandle(o); CloseHandle(e);
      if (!ok) throw new System.ComponentModel.Win32Exception(err);
      CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
      return pi.dwProcessId;
    }

    // Windows 11 slows a process whose windows are hidden or covered: EcoQoS, and timeBeginPeriod(1)
    // stops counting (waits round up to 15.6 ms). Opting out keeps a background game at full speed.
    public static bool NoThrottle(int pid) {
      IntPtr h = OpenProcess(0x0200, false, pid);   // PROCESS_SET_INFORMATION
      if (h == IntPtr.Zero) return false;
      var s = new PPTS(); s.Version = 1; s.ControlMask = 0x1 | 0x4; s.StateMask = 0;   // EXECUTION_SPEED | IGNORE_TIMER_RESOLUTION, both off
      bool ok = SetProcessInformation(h, 4, ref s, Marshal.SizeOf(typeof(PPTS)));       // ProcessPowerThrottling
      CloseHandle(h); return ok;
    }
  }
}
