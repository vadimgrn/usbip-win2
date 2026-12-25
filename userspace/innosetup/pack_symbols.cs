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

                var productName = vi.ProductName == null ? null : vi.ProductName.Trim();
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
                var seenNames = new HashSet<string>(StringComparer.OrdinalIgnoreCase);
                var duplicates = new List<string>();
                var missing = new List<string>();

                foreach (var item in PdbFiles) {
                        var path = Path.GetFullPath(item.ItemSpec);
                        var name = Path.GetFileName(path);
                        if (!File.Exists(path)) {
                                missing.Add(path);
                        } else if (!seenNames.Add(name)) {
                                duplicates.Add(name);
                        } else {
                                fullPaths.Add(path);
                        }
                }

                if (missing.Count > 0) {
                        Log.LogError("Missing PDB file(s): {0}", string.Join(", ", missing));
                        return false;
                }

                if (duplicates.Count > 0) {
                        Log.LogError("Duplicate PDB file name(s): {0}", string.Join(", ", duplicates));
                        return false;
                }

                var configLower = Configuration.ToLowerInvariant();
                var isDebug = configLower == "debug";

                var tarExe = string.IsNullOrWhiteSpace(TarPath)
                        ? Path.Combine(Environment.SystemDirectory, "tar.exe")
                        : TarPath;

                var use7z = !isDebug && Supports7z(tarExe);

                var platformLower = Platform.ToLowerInvariant();
                var baseName = string.Format(
                        "{0}-{1}-{2}-{3}-symbols",
                        productName,
                        appVersion,
                        platformLower,
                        configLower);

                if (!use7z && !isDebug) {
                        Log.LogWarning("tar.exe with liblzma support is not available; falling back to .zip symbols archive.");
                }

                var archivePath = Path.Combine(buildDir, baseName + (use7z ? ".7z" : ".zip"));
                var tempPath = archivePath + ".tmp";

                try {
                        if (File.Exists(tempPath)) {
                                File.Delete(tempPath);
                        }
                        if (use7z) {
                                if (!Create7z(tarExe, tempPath, fullPaths)) {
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

                CleanupStaleArchives(buildDir, productName, platformLower, configLower, archivePath);
                Log.LogMessage(MessageImportance.High, "Created symbols archive: {0}", archivePath);
                return true;
        }

        private void CleanupStaleArchives(
                string buildDir,
                string productName,
                string platformLower,
                string configLower,
                string currentArchivePath)
        {
                var pattern = string.Format("{0}-*-{1}-{2}-symbols.*", productName, platformLower, configLower);
                string[] candidates;
                try {
                        candidates = Directory.GetFiles(buildDir, pattern);
                } catch (Exception ex) {
                        Log.LogWarning("Failed to enumerate stale symbols archives in {0}: {1}", buildDir, ex.Message);
                        return;
                }

                foreach (var candidate in candidates) {
                        var ext = Path.GetExtension(candidate);
                        if (!ext.Equals(".7z", StringComparison.OrdinalIgnoreCase) &&
                            !ext.Equals(".zip", StringComparison.OrdinalIgnoreCase)) {
                                continue;
                        }
                        if (candidate.Equals(currentArchivePath, StringComparison.OrdinalIgnoreCase)) {
                                continue;
                        }
                        try {
                                File.Delete(candidate);
                        } catch (Exception ex) {
                                Log.LogWarning("Failed to delete stale symbols archive {0}: {1}", candidate, ex.Message);
                        }
                }
        }

        private static bool Supports7z(string tarExe)
        {
                if (string.IsNullOrWhiteSpace(tarExe)) {
                        return false;
                }
                var hasDir = tarExe.IndexOfAny(new[] { Path.DirectorySeparatorChar, Path.AltDirectorySeparatorChar }) >= 0 ||
                             Path.IsPathRooted(tarExe);
                if (hasDir && !File.Exists(tarExe)) {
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
                                proc.BeginErrorReadLine();
                                var output = proc.StandardOutput.ReadToEnd();
                                proc.WaitForExit();
                                var isBsdtar =
                                        output.IndexOf("libarchive", StringComparison.OrdinalIgnoreCase) >= 0 ||
                                        output.IndexOf("bsdtar", StringComparison.OrdinalIgnoreCase) >= 0;
                                return proc.ExitCode == 0 &&
                                       isBsdtar &&
                                       output.IndexOf("liblzma", StringComparison.OrdinalIgnoreCase) >= 0;
                        }
                } catch {
                        return false;
                }
        }

        private bool Create7z(string tarExe, string archivePath, IReadOnlyList<string> fullPaths)
        {
                foreach (var fullPath in fullPaths) {
                        var name = Path.GetFileName(fullPath);
                        if (name.StartsWith("@", StringComparison.Ordinal)) {
                                Log.LogError("Cannot archive PDB with leading '@': {0}", fullPath);
                                return false;
                        }
                }

                var commonDir = Path.GetDirectoryName(fullPaths[0]);
                var singleDir = true;
                for (var i = 1; i < fullPaths.Count; i++) {
                        if (!string.Equals(Path.GetDirectoryName(fullPaths[i]), commonDir, StringComparison.OrdinalIgnoreCase)) {
                                singleDir = false;
                                break;
                        }
                }

                var args = new StringBuilder();
                args.Append("--format=7zip -cf ");
                args.Append(QuoteArg(archivePath));

                if (singleDir) {
                        args.Append(" -C ");
                        args.Append(QuoteArg(commonDir));
                        args.Append(" --");
                        foreach (var fullPath in fullPaths) {
                                args.Append(' ');
                                args.Append(QuoteArg(Path.GetFileName(fullPath)));
                        }
                } else {
                        string currentDir = null;
                        foreach (var fullPath in fullPaths) {
                                var dir = Path.GetDirectoryName(fullPath);
                                var name = Path.GetFileName(fullPath);
                                if (name.StartsWith("-", StringComparison.Ordinal)) {
                                        Log.LogError("Cannot archive PDB with leading '-' across multiple directories: {0}", fullPath);
                                        return false;
                                }
                                if (!string.Equals(dir, currentDir, StringComparison.OrdinalIgnoreCase)) {
                                        args.Append(" -C ");
                                        args.Append(QuoteArg(dir));
                                        currentDir = dir;
                                }
                                args.Append(' ');
                                args.Append(QuoteArg(name));
                        }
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
