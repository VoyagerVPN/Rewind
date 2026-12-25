const fs = require('node:fs');
const path = require('node:path');
const cp = require('node:child_process');
const crypto = require('node:crypto');
const { restoreWindowsEnvironment } = require('./windows-build-env.cjs');
const { resolveToolchain } = require('./build-native-capture.cjs');

restoreWindowsEnvironment();

const root = path.resolve(__dirname, '..');
const cache = path.join(root, '.cache');
const outDir = path.join(cache, 'media-core');
const tmpDir = path.join(cache, 'tmp');

const FFMPEG_RELEASE_TAG = 'autobuild-2026-12-24-14-01';
const FFMPEG_ARCHIVE_NAME = 'ffmpeg-n9.1-58-gdc3fa0e87b-win64-lgpl-shared-9.1.zip';
const FFMPEG_ARCHIVE_URL = `https://github.com/FFmpeg-Builds/FFmpeg-Builds/releases/download/${FFMPEG_RELEASE_TAG}/${FFMPEG_ARCHIVE_NAME}`;
const FFMPEG_ARCHIVE_SHA256 = 'ef7f4a6d1a268cdff484d0d92d44746401b04aa2bfa6d3da08fd56f84417b9e5';
const FFMPEG_INNER_DIR = 'ffmpeg-n9.1-58-gdc3fa0e87b-win64-lgpl-shared-9.1';

const RUNTIME_DLLS = [
  'avutil-61.dll',
  'swresample-7.dll',
  'swscale-10.dll',
  'avcodec-63.dll',
  'avformat-63.dll',
];

const IMPORT_LIBS = [
  'avutil.lib',
  'swresample.lib',
  'swscale.lib',
  'avcodec.lib',
  'avformat.lib',
];

function sha256File(filePath) {
  const hash = crypto.createHash('sha256');
  hash.update(fs.readFileSync(filePath));
  return hash.digest('hex');
}

function run(exe, args, options = {}) {
  const result = cp.spawnSync(exe, args, {
    cwd: outDir,
    shell: false,
    windowsHide: true,
    encoding: 'utf8',
    ...options,
  });
  if (result.error) throw result.error;
  if (result.status !== 0) {
    throw new Error((result.stdout || '') + (result.stderr || '') || `${path.basename(exe)} exited with code ${result.status}`);
  }
  return (result.stdout || '') + (result.stderr || '');
}

function resolveSdkCacheDir() {
  const configured = process.env.REWIND_FFMPEG_SDK_CACHE;
  return configured && configured.trim() ? path.resolve(configured.trim()) : path.join(cache, 'ffmpeg-lgpl');
}

function isSdkReady(sdkRoot) {
  const license = path.join(sdkRoot, 'LICENSE.txt');
  if (!fs.existsSync(license)) return false;
  if (!fs.existsSync(path.join(sdkRoot, 'include', 'libavformat', 'avformat.h'))) return false;
  for (const dll of RUNTIME_DLLS) {
    if (!fs.existsSync(path.join(sdkRoot, 'bin', dll))) return false;
  }
  for (const lib of IMPORT_LIBS) {
    if (!fs.existsSync(path.join(sdkRoot, 'lib', lib))) return false;
  }
  return true;
}

async function ensureFfmpegSdk() {
  const sdkCacheDir = resolveSdkCacheDir();
  const extractDir = path.join(sdkCacheDir, 'extract');
  const sdkRoot = path.join(extractDir, FFMPEG_INNER_DIR);
  const stampFile = path.join(sdkCacheDir, 'sdk.sha256');

  if (isSdkReady(sdkRoot) && fs.existsSync(stampFile) && fs.readFileSync(stampFile, 'utf8').trim() === FFMPEG_ARCHIVE_SHA256) {
    return sdkRoot;
  }

  fs.mkdirSync(sdkCacheDir, { recursive: true });
  const archivePath = path.join(sdkCacheDir, FFMPEG_ARCHIVE_NAME);
  let needDownload = true;
  if (fs.existsSync(archivePath)) {
    if (sha256File(archivePath) === FFMPEG_ARCHIVE_SHA256) {
      needDownload = false;
    } else {
      fs.rmSync(archivePath, { force: true });
    }
  }

  if (needDownload) {
    const response = await fetch(FFMPEG_ARCHIVE_URL, {
      headers: { 'User-Agent': 'Rewind-Build' },
      signal: AbortSignal.timeout(180_000),
    });
    if (!response.ok) throw new Error(`FFmpeg LGPL SDK download failed: HTTP ${response.status}`);
    const bytes = Buffer.from(await response.arrayBuffer());
    const actual = crypto.createHash('sha256').update(bytes).digest('hex');
    if (actual !== FFMPEG_ARCHIVE_SHA256) {
      throw new Error(`FFmpeg LGPL SDK SHA-256 mismatch: expected ${FFMPEG_ARCHIVE_SHA256}, got ${actual}`);
    }
    const tempArchive = `${archivePath}.${process.pid}.tmp`;
    fs.writeFileSync(tempArchive, bytes);
    fs.renameSync(tempArchive, archivePath);
  }

  if (!isSdkReady(sdkRoot)) {
    const tempExtract = path.join(sdkCacheDir, `extract.${process.pid}.tmp`);
    fs.rmSync(tempExtract, { recursive: true, force: true });
    fs.mkdirSync(tempExtract, { recursive: true });
    const ps = path.join(process.env.SystemRoot || 'C:\\Windows', 'System32', 'WindowsPowerShell', 'v1.0', 'powershell.exe');
    run(ps, [
      '-NoProfile', '-NonInteractive', '-WindowStyle', 'Hidden', '-Command',
      `Expand-Archive -LiteralPath '${archivePath.replaceAll("'", "''")}' -DestinationPath '${tempExtract.replaceAll("'", "''")}' -Force`,
    ], { cwd: sdkCacheDir });

    fs.mkdirSync(extractDir, { recursive: true });
    const unpackedInner = path.join(tempExtract, FFMPEG_INNER_DIR);
    if (!isSdkReady(unpackedInner)) {
      fs.rmSync(tempExtract, { recursive: true, force: true });
      throw new Error('Extracted FFmpeg LGPL SDK is missing required headers, import libs, or runtime DLLs');
    }
    if (!isSdkReady(sdkRoot)) {
      fs.rmSync(sdkRoot, { recursive: true, force: true });
      fs.renameSync(unpackedInner, sdkRoot);
    }
    fs.rmSync(tempExtract, { recursive: true, force: true });
  }

  const tempStamp = `${stampFile}.${process.pid}.tmp`;
  fs.writeFileSync(tempStamp, `${FFMPEG_ARCHIVE_SHA256}\n`, 'utf8');
  fs.renameSync(tempStamp, stampFile);
  return sdkRoot;
}

function copyIfChanged(source, destination) {
  if (fs.existsSync(destination)) {
    const srcStat = fs.statSync(source);
    const dstStat = fs.statSync(destination);
    if (srcStat.size === dstStat.size && Math.trunc(srcStat.mtimeMs) === Math.trunc(dstStat.mtimeMs)) {
      return;
    }
  }
  fs.copyFileSync(source, destination);
}

async function build() {
  fs.mkdirSync(outDir, { recursive: true });
  fs.mkdirSync(tmpDir, { recursive: true });

  const toolchain = resolveToolchain();
  const sdkRoot = await ensureFfmpegSdk();
  const sourceDir = path.join(root, 'src', 'MediaCore');
  const sources = fs.readdirSync(sourceDir)
    .filter(name => name.endsWith('.cpp'))
    .sort()
    .map(name => path.join(sourceDir, name));
  if (!sources.length) throw new Error(`No C++ sources found in ${sourceDir}`);

  const objDir = path.join(outDir, 'obj');
  fs.mkdirSync(objDir, { recursive: true });

  const ffmpegInclude = path.join(sdkRoot, 'include');
  const ffmpegLib = path.join(sdkRoot, 'lib');
  const env = {
    ...toolchain.env,
    LIB: `${ffmpegLib};${toolchain.env.LIB}`,
    TEMP: tmpDir,
    TMP: tmpDir,
  };

  const objects = [];
  for (const source of sources) {
    const base = path.basename(source, '.cpp');
    const objPath = path.join(objDir, `${base}.obj`);
    const clOut = run(toolchain.clExe, [
      '/nologo', '/c', '/std:c++20', '/O2', '/EHsc', '/MT',
      '/W4', '/WX', '/permissive-', '/utf-8', '/sdl', '/guard:cf',
      '/DREWIND_MEDIA_CORE_EXPORTS',
      '/Zi', '/FS', '/Fd' + path.join(objDir, 'Rewind.MediaCore.vc.pdb'),
      '/external:anglebrackets', '/external:W0', '/external:I', ffmpegInclude,
      '/I', sourceDir,
      '/Fo' + objPath,
      source,
    ], { env });
    if (clOut.trim()) console.log(clOut.trimEnd());
    objects.push(objPath);
  }

  const dllPath = path.join(outDir, 'Rewind.MediaCore.dll');
  const libPath = path.join(outDir, 'Rewind.MediaCore.lib');
  const linkOut = run(toolchain.linkExe, [
    '/nologo', '/DLL', '/INCREMENTAL:NO', '/MANIFEST:NO',
    '/DEBUG', '/PDB:' + path.join(outDir, 'Rewind.MediaCore.pdb'),
    '/GUARD:CF', '/CETCOMPAT', '/OPT:REF', '/OPT:ICF',
    '/IMPLIB:' + libPath,
    '/OUT:' + dllPath,
    ...objects,
    ...IMPORT_LIBS,
    'kernel32.lib',
  ], { env });
  if (linkOut.trim()) console.log(linkOut.trimEnd());

  for (const dll of RUNTIME_DLLS) {
    copyIfChanged(path.join(sdkRoot, 'bin', dll), path.join(outDir, dll));
  }
  copyIfChanged(path.join(sdkRoot, 'LICENSE.txt'), path.join(outDir, 'LICENSE.LGPL-3.0.txt'));

  return { dllPath, libPath, outDir, sdkRoot };
}

module.exports = {
  root,
  cache,
  mediaCoreOutDir: outDir,
  tmpDir,
  RUNTIME_DLLS,
  IMPORT_LIBS,
  FFMPEG_ARCHIVE_SHA256,
  ensureFfmpegSdk,
  build,
};

if (require.main === module) {
  build().catch(error => {
    console.error(error instanceof Error ? error.message : String(error));
    process.exitCode = 1;
  });
}
