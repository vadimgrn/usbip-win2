// Copyright (c) 2026 Vadym Hrynchyshyn <vadimgrn@gmail.com>

using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.IO;
using System.IO.Compression;
using System.Text;
using Microsoft.Build.Framework;
using Microsoft.Build.Utilities;

public sealed class PackSymbolsTask : Task
{
        [Required]
        public string ExePath { get; set; }

        [Required]
        public string Platform { get; set; }

        [Required]
        public string Configuration { get; set; }

        [Required]
        public ITaskItem[] PdbFiles { get; set; }

        public string TarPath { get; set; }

        public override bool Execute()
        {
                if (!File.Exists(ExePath)) {
                        Log.LogError("Executable not found: {0}", ExePath);
                        return false;
                }

                var buildDir = Path.GetDirectoryName(Path.GetFullPath(ExePath));
                var vi = FileVersionInfo.GetVersionInfo(ExePath);

                var productName = vi.ProductName;
                if (string.IsNullOrWhiteSpace(productName)) {
                        Log.LogError("ProductName version resource is missing in: {0}", ExePath);
                        return false;
                }

                var appVersion = string.Format(
                        "{0}.{1}.{2}.{3}",
                        vi.FileMajorPart,
                        vi.FileMinorPart,
                        vi.FileBuildPart,
                        vi.FilePrivatePart);

                if (PdbFiles == null || PdbFiles.Length == 0) {
                        Log.LogError("No PDB files specified.");
                        return false;
                }

                var fullPaths = new List<string>(PdbFiles.Length);
                var fileNames = new List<string>(PdbFiles.Length);
                var missing = new List<string>();

                foreach (var item in PdbFiles) {
                        var path = item.ItemSpec;
                        var name = Path.GetFileName(path);
                        if (!File.Exists(path)) {
                                missing.Add(name);
                        } else {
                                fullPaths.Add(path);
                                fileNames.Add(name);
                        }
                }

                if (missing.Count > 0) {
                        Log.LogError("Missing PDB file(s) in {0}: {1}", buildDir, string.Join(", ", missing));
                        return false;
                }

                var configLower = Configuration.ToLowerInvariant();
                var isDebug = configLower == "debug";

                var tarExe = string.IsNullOrWhiteSpace(TarPath)
                        ? Path.Combine(Environment.SystemDirectory, "tar.exe")
                        : TarPath;

                var use7z = !isDebug && Supports7z(tarExe);

                var baseName = string.Format(
                        "{0}-{1}-{2}-{3}-symbols",
                        productName,
                        appVersion,
                        Platform.ToLowerInvariant(),
                        configLower);

                if (!use7z && !isDebug) {
                        Log.LogWarning("tar.exe with liblzma support is not available; falling back to .zip symbols archive.");
                }

                var archivePath = Path.Combine(buildDir, baseName + (use7z ? ".7z" : ".zip"));
                var tempPath = archivePath + ".tmp";

                if (File.Exists(tempPath)) {
                        File.Delete(tempPath);
                }

                try {
                        if (use7z) {
                                if (!Create7z(tarExe, tempPath, buildDir, fileNames)) {
                                        return false;
                                }
                        } else {
                                var level = isDebug ? CompressionLevel.Fastest : CompressionLevel.Optimal;
                                CreateZip(tempPath, fullPaths, level);
                        }

                        if (File.Exists(archivePath)) {
                                File.Replace(tempPath, archivePath, null);
                        } else {
                                File.Move(tempPath, archivePath);
                        }
                } catch (Exception ex) {
                        Log.LogErrorFromException(ex, showStackTrace: false);
                        return false;
                } finally {
                        if (File.Exists(tempPath)) {
                                try {
                                        File.Delete(tempPath);
                                } catch {
                                }
                        }
                }

                Log.LogMessage(MessageImportance.High, "Created symbols archive: {0}", archivePath);
                return true;
        }

        private static bool Supports7z(string tarExe)
        {
                if (string.IsNullOrWhiteSpace(tarExe) || !File.Exists(tarExe)) {
                        return false;
                }

                try {
                        var psi = new ProcessStartInfo {
                                FileName = tarExe,
                                Arguments = "--version",
                                RedirectStandardOutput = true,
                                RedirectStandardError = true,
                                UseShellExecute = false,
                                CreateNoWindow = true
                        };

                        using (var proc = Process.Start(psi)) {
                                if (proc == null) {
                                        return false;
                                }
                                var output = proc.StandardOutput.ReadToEnd();
                                proc.WaitForExit();
                                return proc.ExitCode == 0 &&
                                       output.IndexOf("liblzma", StringComparison.OrdinalIgnoreCase) >= 0;
                        }
                } catch {
                        return false;
                }
        }

        private bool Create7z(string tarExe, string archivePath, string workingDir, IReadOnlyList<string> fileNames)
        {
                var args = new StringBuilder();
                args.Append("--format=7zip -cf ");
                args.Append(QuoteArg(archivePath));
                args.Append(" -C ");
                args.Append(QuoteArg(workingDir));
                foreach (var name in fileNames) {
                        args.Append(' ');
                        args.Append(QuoteArg(name));
                }

                var psi = new ProcessStartInfo {
                        FileName = tarExe,
                        Arguments = args.ToString(),
                        RedirectStandardError = true,
                        UseShellExecute = false,
                        CreateNoWindow = true
                };

                using (var proc = Process.Start(psi)) {
                        if (proc == null) {
                                Log.LogError("Failed to start: {0}", tarExe);
                                return false;
                        }
                        var err = proc.StandardError.ReadToEnd();
                        proc.WaitForExit();
                        if (proc.ExitCode != 0) {
                                Log.LogError("tar.exe failed with exit code {0}: {1}", proc.ExitCode, err.Trim());
                                return false;
                        }
                }

                return true;
        }

        private static void CreateZip(string archivePath, IReadOnlyList<string> fullPaths, CompressionLevel level)
        {
                using (var zip = ZipFile.Open(archivePath, ZipArchiveMode.Create)) {
                        foreach (var fullPath in fullPaths) {
                                ZipFileExtensions.CreateEntryFromFile(
                                        zip,
                                        fullPath,
                                        Path.GetFileName(fullPath),
                                        level);
                        }
                }
        }

        private static string QuoteArg(string arg)
        {
                if (string.IsNullOrEmpty(arg)) {
                        return "\"\"";
                }
                if (arg.IndexOfAny(new[] { ' ', '\t', '"' }) < 0) {
                        return arg;
                }

                var sb = new StringBuilder();
                sb.Append('"');
                var backslashes = 0;
                foreach (var ch in arg) {
                        if (ch == '\\') {
                                backslashes++;
                        } else if (ch == '"') {
                                sb.Append('\\', backslashes * 2 + 1);
                                sb.Append('"');
                                backslashes = 0;
                        } else {
                                sb.Append('\\', backslashes);
                                sb.Append(ch);
                                backslashes = 0;
                        }
                }
                sb.Append('\\', backslashes * 2);
                sb.Append('"');
                return sb.ToString();
        }
}
