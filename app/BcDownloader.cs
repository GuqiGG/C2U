using System;
using System.Collections.Generic;
using System.Globalization;
using System.IO;
using System.Net;
using System.Net.Http;
using System.Security.Authentication;
using System.Security.Cryptography;
using System.Text;
using System.Text.RegularExpressions;
using System.Threading;
using System.Threading.Tasks;

namespace C2ULauncher
{
    public static class BcDownloader
    {
        private const string ArtifactName = "c2u-bccompress.exe";
        private const int ManifestLimit = 16 * 1024;
        private const int BufferSize = 64 * 1024;
        private static readonly Uri ReleaseDirectory = new Uri("https://c2u.gvqi.top/bccompress/");
        private static readonly SemaphoreSlim InstallGate = new SemaphoreSlim(1, 1);
        private static readonly HttpClient Client = new HttpClient(new HttpClientHandler
        {
            AllowAutoRedirect = false,
            AutomaticDecompression = DecompressionMethods.None,
            SslProtocols = SslProtocols.Tls12,
            UseCookies = false
        });

        public static async Task<string> InstallAsync(string installRoot, IProgress<string> progress)
        {
            if (string.IsNullOrWhiteSpace(installRoot))
                throw new ArgumentException("An installation root is required.", "installRoot");

            string toolsDirectory = Path.Combine(Path.GetFullPath(installRoot), "tools");
            string directory = Path.Combine(toolsDirectory, "bccompress");
            string destination = Path.Combine(directory, ArtifactName);

            await InstallGate.WaitAsync().ConfigureAwait(false);
            try
            {
                Report(progress, "正在检查 BC 压缩工具版本…");
                Manifest manifest = await FetchManifestAsync().ConfigureAwait(false);
                EnsureLocalDirectory(toolsDirectory);
                EnsureLocalDirectory(directory);
                if (MatchesArtifact(destination, manifest))
                {
                    Report(progress, "BC 压缩工具已就绪（" + manifest.Release + "）");
                    return destination;
                }

                string stagedPath = Path.Combine(directory, "." + Guid.NewGuid().ToString("N") + ".part");
                try
                {
                    Report(progress, "正在下载 BC 压缩工具（" + manifest.Release + "）…");
                    await DownloadArtifactAsync(stagedPath, manifest).ConfigureAwait(false);
                    Report(progress, "正在校验 BC 压缩工具…");
                    if (!MatchesArtifact(stagedPath, manifest))
                        throw new InvalidDataException("The BC compressor artifact failed SHA-256 verification.");

                    PublishArtifact(stagedPath, destination, manifest);
                }
                finally
                {
                    try { File.Delete(stagedPath); }
                    catch (IOException) { }
                    catch (UnauthorizedAccessException) { }
                }

                Report(progress, "BC 压缩工具已安装（" + manifest.Release + "）");
                return destination;
            }
            finally
            {
                InstallGate.Release();
            }
        }

        private static async Task<Manifest> FetchManifestAsync()
        {
            using (var timeout = new CancellationTokenSource(TimeSpan.FromSeconds(30)))
            using (var response = await OpenAsync("manifest.json", timeout.Token).ConfigureAwait(false))
            using (timeout.Token.Register(response.Dispose))
            using (var body = await response.Content.ReadAsStreamAsync().ConfigureAwait(false))
            using (var manifestBytes = new MemoryStream())
            {
                long? length = response.Content.Headers.ContentLength;
                if (length.HasValue && (length.Value <= 0 || length.Value > ManifestLimit))
                    throw new InvalidDataException("The BC compressor manifest has an invalid content length.");

                var buffer = new byte[4096];
                int read;
                while ((read = await body.ReadAsync(buffer, 0, buffer.Length, timeout.Token).ConfigureAwait(false)) != 0)
                {
                    if (manifestBytes.Length + read > ManifestLimit)
                        throw new InvalidDataException("The BC compressor manifest is too large.");
                    manifestBytes.Write(buffer, 0, read);
                }

                timeout.Token.ThrowIfCancellationRequested();
                if (length.HasValue && manifestBytes.Length != length.Value)
                    throw new InvalidDataException("The BC compressor manifest is incomplete.");

                byte[] bytes = manifestBytes.ToArray();
                int start = bytes.Length >= 3 && bytes[0] == 0xef && bytes[1] == 0xbb && bytes[2] == 0xbf ? 3 : 0;
                return new ManifestReader(new UTF8Encoding(false, true).GetString(bytes, start, bytes.Length - start)).Read();
            }
        }

        private static async Task DownloadArtifactAsync(string path, Manifest manifest)
        {
            using (var timeout = new CancellationTokenSource(TimeSpan.FromMinutes(10)))
            using (var response = await OpenAsync(ArtifactName, timeout.Token).ConfigureAwait(false))
            using (timeout.Token.Register(response.Dispose))
            using (var body = await response.Content.ReadAsStreamAsync().ConfigureAwait(false))
            using (var file = new FileStream(path, FileMode.CreateNew, FileAccess.Write, FileShare.None, BufferSize, true))
            {
                long? length = response.Content.Headers.ContentLength;
                if (length.HasValue && length.Value != manifest.Size)
                    throw new InvalidDataException("The BC compressor artifact content length differs from its manifest.");

                var buffer = new byte[BufferSize];
                long remaining = manifest.Size;
                int read;
                while ((read = await body.ReadAsync(buffer, 0, buffer.Length, timeout.Token).ConfigureAwait(false)) != 0)
                {
                    if (read > remaining)
                        throw new InvalidDataException("The BC compressor artifact exceeds its manifest size.");
                    await file.WriteAsync(buffer, 0, read, timeout.Token).ConfigureAwait(false);
                    remaining -= read;
                }

                timeout.Token.ThrowIfCancellationRequested();
                if (remaining != 0)
                    throw new InvalidDataException("The BC compressor artifact download is incomplete.");
                file.Flush(true);
            }
        }

        private static async Task<HttpResponseMessage> OpenAsync(string fileName, CancellationToken cancellationToken)
        {
            Uri uri = new Uri(ReleaseDirectory, fileName);
            HttpResponseMessage response = await Client.GetAsync(uri, HttpCompletionOption.ResponseHeadersRead, cancellationToken)
                .ConfigureAwait(false);
            if (response.StatusCode == HttpStatusCode.OK && response.Content.Headers.ContentEncoding.Count == 0)
                return response;

            var statusCode = response.StatusCode;
            response.Dispose();
            throw new HttpRequestException("Unexpected HTTP response from the BC compressor release directory ("
                + (int)statusCode + ").");
        }

        private static void EnsureLocalDirectory(string path)
        {
            Directory.CreateDirectory(path);
            if ((File.GetAttributes(path) & FileAttributes.ReparsePoint) != 0)
                throw new IOException("The BC compressor installation directory is a reparse point: " + path);
        }

        private static bool MatchesArtifact(string path, Manifest manifest)
        {
            try
            {
                if ((File.GetAttributes(path) & (FileAttributes.ReparsePoint | FileAttributes.Directory)) != 0)
                    throw new IOException("The BC compressor artifact path is not a regular file: " + path);

                using (var file = new FileStream(path, FileMode.Open, FileAccess.Read, FileShare.Read))
                using (var sha256 = SHA256.Create())
                {
                    if (file.Length != manifest.Size)
                        return false;
                    string actualHash = BitConverter.ToString(sha256.ComputeHash(file)).Replace("-", "");
                    return string.Equals(actualHash, manifest.Sha256, StringComparison.OrdinalIgnoreCase);
                }
            }
            catch (FileNotFoundException)
            {
                return false;
            }
        }

        private static void PublishArtifact(string stagedPath, string destination, Manifest manifest)
        {
            // The staging file shares a directory and volume with the final path.
            try
            {
                if (File.Exists(destination))
                    File.Replace(stagedPath, destination, null);
                else
                    File.Move(stagedPath, destination);
            }
            catch (IOException)
            {
                // Another launcher process may have installed the same artifact concurrently.
                if (!MatchesArtifact(destination, manifest))
                    throw;
            }
        }

        private static void Report(IProgress<string> progress, string message)
        {
            if (progress != null)
                progress.Report(message);
        }

        private sealed class Manifest
        {
            public string Release;
            public string Sha256;
            public long Size;
        }

        private sealed class ManifestReader
        {
            private static readonly Regex StringToken = new Regex(@"\G""(?:[^""\\\x00-\x1f]|\\(?:[""\\/bfnrt]|u[0-9a-fA-F]{4}))*""");
            private static readonly Regex EscapeToken = new Regex(@"\\(u[0-9a-fA-F]{4}|.)");
            private static readonly Regex IntegerToken = new Regex(@"\G(?:0|[1-9][0-9]*)");
            private static readonly Regex Sha256Pattern = new Regex(@"\A[0-9a-fA-F]{64}\z");
            private readonly string text;
            private int position;

            public ManifestReader(string text)
            {
                this.text = text;
            }

            public Manifest Read()
            {
                var manifest = new Manifest();
                int fields = ReadObject(delegate(string key)
                {
                    switch (key)
                    {
                        case "version":
                            if (ReadInteger() != 1)
                                throw InvalidManifest();
                            break;
                        case "release":
                            manifest.Release = ReadString();
                            if (string.IsNullOrWhiteSpace(manifest.Release))
                                throw InvalidManifest();
                            foreach (char character in manifest.Release)
                            {
                                if (char.IsControl(character) || char.GetUnicodeCategory(character) == UnicodeCategory.Format)
                                    throw InvalidManifest();
                            }
                            break;
                        case "windowsX64":
                            ReadArtifact(manifest);
                            break;
                        default:
                            throw InvalidManifest();
                    }
                });

                SkipWhitespace();
                if (fields != 3 || position != text.Length)
                    throw InvalidManifest();
                return manifest;
            }

            private void ReadArtifact(Manifest manifest)
            {
                int fields = ReadObject(delegate(string key)
                {
                    switch (key)
                    {
                        case "file":
                            if (ReadString() != ArtifactName)
                                throw InvalidManifest();
                            break;
                        case "sha256":
                            manifest.Sha256 = ReadString();
                            if (!Sha256Pattern.IsMatch(manifest.Sha256))
                                throw InvalidManifest();
                            break;
                        case "size":
                            manifest.Size = ReadInteger();
                            if (manifest.Size <= 0)
                                throw InvalidManifest();
                            break;
                        default:
                            throw InvalidManifest();
                    }
                });

                if (fields != 3)
                    throw InvalidManifest();
            }

            private int ReadObject(Action<string> readValue)
            {
                var fields = new HashSet<string>(StringComparer.Ordinal);
                Expect('{');
                if (Take('}'))
                    return 0;

                do
                {
                    string key = ReadString();
                    if (!fields.Add(key))
                        throw InvalidManifest();
                    Expect(':');
                    readValue(key);
                } while (Take(','));
                Expect('}');
                return fields.Count;
            }

            private string ReadString()
            {
                Match token = ReadToken(StringToken);
                string value = EscapeToken.Replace(token.Value.Substring(1, token.Length - 2), DecodeEscape);
                for (int index = 0; index < value.Length; index++)
                {
                    if (!char.IsSurrogate(value[index]))
                        continue;
                    if (!char.IsSurrogatePair(value, index))
                        throw InvalidManifest();
                    index++;
                }
                return value;
            }

            private static string DecodeEscape(Match match)
            {
                string escape = match.Groups[1].Value;
                switch (escape[0])
                {
                    case 'b': return "\b";
                    case 'f': return "\f";
                    case 'n': return "\n";
                    case 'r': return "\r";
                    case 't': return "\t";
                    case 'u': return ((char)int.Parse(escape.Substring(1), NumberStyles.HexNumber, CultureInfo.InvariantCulture)).ToString();
                    default: return escape;
                }
            }

            private long ReadInteger()
            {
                long value;
                if (!long.TryParse(ReadToken(IntegerToken).Value, NumberStyles.None, CultureInfo.InvariantCulture, out value))
                    throw InvalidManifest();
                return value;
            }

            private Match ReadToken(Regex pattern)
            {
                SkipWhitespace();
                Match token = pattern.Match(text, position);
                if (!token.Success)
                    throw InvalidManifest();
                position += token.Length;
                return token;
            }

            private void Expect(char character)
            {
                if (!Take(character))
                    throw InvalidManifest();
            }

            private bool Take(char character)
            {
                SkipWhitespace();
                if (position == text.Length || text[position] != character)
                    return false;
                position++;
                return true;
            }

            private void SkipWhitespace()
            {
                while (position < text.Length && " \t\r\n".IndexOf(text[position]) >= 0)
                    position++;
            }

            private static InvalidDataException InvalidManifest()
            {
                return new InvalidDataException("Invalid BC compressor release manifest (expected schema version 1).");
            }
        }
    }
}
