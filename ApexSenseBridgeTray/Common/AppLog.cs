using System;
using System.Globalization;
using System.IO;
using System.Text;

namespace ApexSenseBridgeTray.Common
{
    internal static class AppLog
    {
        // Test runs set this variable so that they never write into the user's own logs.
        internal const string DirectoryVariable = "BEITONGSENSEBRIDGE_LOG_DIR";
        // A log that reaches this size becomes <name>.old.log, replacing the previous one.
        internal const long MaximumBytes = 1024 * 1024;

        private static readonly object SyncRoot = new object();

        public static string DefaultDirectory
        {
            get
            {
                var chosen = Environment.GetEnvironmentVariable(DirectoryVariable);
                if (!string.IsNullOrWhiteSpace(chosen)) return chosen;
                return Path.Combine(
                    Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData),
                    "BeitongSenseBridge", "logs");
            }
        }

        public static void WriteLine(string fileName, string message)
        {
            WriteLine(DefaultDirectory, fileName, message);
        }

        public static void WriteLine(string directory, string fileName, string message)
        {
            try
            {
                if (string.IsNullOrWhiteSpace(directory) || string.IsNullOrWhiteSpace(fileName))
                    return;

                var safeFileName = Path.GetFileName(fileName);
                if (string.IsNullOrWhiteSpace(safeFileName)) return;

                lock (SyncRoot)
                {
                    if (!Directory.Exists(directory)) Directory.CreateDirectory(directory);
                    var path = Path.Combine(directory, safeFileName);
                    RotateIfFull(path);
                    File.AppendAllText(
                        path,
                        DateTime.Now.ToString("s", CultureInfo.InvariantCulture) + " " +
                        (message ?? string.Empty) + "\r\n",
                        new UTF8Encoding(false));
                }
            }
            catch
            {
                // Logging must never take down process monitoring or the tray UI.
            }
        }

        private static void RotateIfFull(string path)
        {
            try
            {
                var file = new FileInfo(path);
                if (!file.Exists || file.Length < MaximumBytes) return;
                var previous = Path.ChangeExtension(path, ".old" + Path.GetExtension(path));
                File.Delete(previous);
                File.Move(path, previous);
            }
            catch
            {
                // Another program holds the file: keep appending and try again on the next line.
            }
        }
    }
}
