const fs = require('node:fs');
const path = require('node:path');
const cp = require('node:child_process');
const crypto = require('node:crypto');
const { restoreWindowsEnvironment } = require('./windows-build-env.cjs');

restoreWindowsEnvironment();

const root = path.resolve(__dirname, '..');
const cache = path.join(root, '.cache');
const dir = path.join(cache, 'capture-worker');
const tmpDir = path.join(cache, 'tmp');
fs.mkdirSync(dir, { recursive: true });
fs.mkdirSync(tmpDir, { recursive: true });

const identityModule = require('./build-identity.cjs');

// Закреплённый commit для тега n13.0.19.0 репозитория FFmpeg/nv-codec-headers.
const NVENC_COMMIT = 'e844e5b26f46bb77479f063029595293aa8f812d';
const NVENC_HEADER_URL = `https://raw.githubusercontent.com/FFmpeg/nv-codec-headers/${NVENC_COMMIT}/include/ffnvcodec/nvEncodeAPI.h`;
const NVENC_HEADER_SHA256 = '4fe4094541ef0f8a13249d97a8692dc5f835a6e9dd42eeadb3e2f7321d54dc7e';

const SHADER_SPECS = [
  { file: 'Transform.hlsl', entry: 'vs', profile: 'vs_5_0', variable: 'g_transformVsShader' },
  { file: 'Transform.hlsl', entry: 'ps', profile: 'ps_5_0', variable: 'g_transformPsShader' },
  { file: 'Transform.hlsl', entry: 'psTransformY', profile: 'ps_5_0', variable: 'g_transformPsYShader' },
  { file: 'Transform.hlsl', entry: 'psTransformUV', profile: 'ps_5_0', variable: 'g_transformPsUVShader' },
  { file: 'VideoConvert.hlsl', entry: 'vs', profile: 'vs_5_0', variable: 'g_videoConvertVsShader' },
  { file: 'VideoConvert.hlsl', entry: 'psY', profile: 'ps_5_0', variable: 'g_videoConvertPsYShader' },
  { file: 'VideoConvert.hlsl', entry: 'psUV', profile: 'ps_5_0', variable: 'g_videoConvertPsUVShader' },
];

function compareVersions(a, b) {
  const pa = a.split('.').map(part => Number.parseInt(part, 10) || 0);
  const pb = b.split('.').map(part => Number.parseInt(part, 10) || 0);
  const len = Math.max(pa.length, pb.length);
  for (let i = 0; i < len; i++) {
    const diff = (pa[i] || 0) - (pb[i] || 0);
    if (diff !== 0) return diff;
  }
  return 0;
}

function sha256Hex(buffer) {
  return crypto.createHash('sha256').update(buffer).digest('hex');
}

function run(exe, args, extra = {}) {
  const r = cp.spawnSync(exe, args, {
    cwd: dir,
    shell: false,
    windowsHide: true,
    encoding: 'utf8',
    ...extra,
  });
  if (r.error) throw r.error;
  if (r.status !== 0) {
    throw new Error((r.stdout || '') + (r.stderr || '') || `${path.basename(exe)} exited with code ${r.status}`);
  }
  return (r.stdout || '') + (r.stderr || '');
}

let cachedToolchain = null;

function resolveToolchain() {
  if (cachedToolchain) return cachedToolchain;

  const programFilesX86 = process.env['ProgramFiles(x86)'] || 'C:/Program Files (x86)';
  const vswhere = path.join(programFilesX86, 'Microsoft Visual Studio', 'Installer', 'vswhere.exe');
  const vs = run(vswhere, [
    '-latest',
    '-products', '*',
    '-requires', 'Microsoft.VisualStudio.Component.VC.Tools.x86.x64',
    '-property', 'installationPath',
  ]).trim();
  if (!vs) throw new Error('Visual Studio Build Tools with MSVC x64 not found');

  const vc = path.join(vs, 'VC', 'Tools', 'MSVC');
  const msvcVersions = fs.readdirSync(vc).filter(name => /^\d+(\.\d+)*$/.test(name)).sort(compareVersions);
  if (!msvcVersions.length) throw new Error(`No MSVC toolset versions found in ${vc}`);
  const tools = path.join(vc, msvcVersions.at(-1));

  const sdk = path.join(programFilesX86, 'Windows Kits', '10');
  const sdkVersions = fs.readdirSync(path.join(sdk, 'Include')).filter(s => /^10\.\d+(\.\d+)*$/.test(s)).sort(compareVersions);
  if (!sdkVersions.length) throw new Error(`No Windows 10/11 SDK versions found in ${sdk}`);
  const version = sdkVersions.at(-1);

  const clExe = path.join(tools, 'bin', 'Hostx64', 'x64', 'cl.exe');
  const linkExe = path.join(tools, 'bin', 'Hostx64', 'x64', 'link.exe');
  const dumpbinExe = path.join(tools, 'bin', 'Hostx64', 'x64', 'dumpbin.exe');
  const rcExe = path.join(sdk, 'bin', version, 'x64', 'rc.exe');
  const fxcExe = path.join(sdk, 'bin', version, 'x64', 'fxc.exe');
  if (!fs.existsSync(fxcExe)) throw new Error(`Windows SDK fxc.exe not found: ${fxcExe}`);

  const env = {
    ...process.env,
    INCLUDE: [
      path.join(tools, 'include'),
      ...['ucrt', 'shared', 'um', 'winrt', 'cppwinrt'].map(p => path.join(sdk, 'Include', version, p)),
    ].join(';'),
    LIB: [
      path.join(tools, 'lib', 'x64'),
      ...['ucrt', 'um'].map(p => path.join(sdk, 'Lib', version, p, 'x64')),
    ].join(';'),
    TEMP: tmpDir,
    TMP: tmpDir,
  };

  cachedToolchain = {
    vs,
    tools,
    sdk,
    sdkVersion: version,
    clExe,
    linkExe,
    dumpbinExe,
    rcExe,
    fxcExe,
    env,
  };
  return cachedToolchain;
}

async function ensureNvencHeader() {
  const header = path.join(dir, 'nvEncodeAPI.h');
  if (fs.existsSync(header)) {
    const existingHash = sha256Hex(fs.readFileSync(header));
    if (existingHash === NVENC_HEADER_SHA256) return header;
    fs.rmSync(header, { force: true });
  }
  const response = await fetch(NVENC_HEADER_URL, { signal: AbortSignal.timeout(30000) });
  if (!response.ok) throw new Error(`NVENC header download failed: HTTP ${response.status}`);
  const bytes = Buffer.from(await response.arrayBuffer());
  const actualHash = sha256Hex(bytes);
  if (actualHash !== NVENC_HEADER_SHA256) {
    throw new Error(`NVENC header SHA-256 mismatch: expected ${NVENC_HEADER_SHA256}, got ${actualHash}`);
  }
  const tempFile = `${header}.${process.pid}.tmp`;
  fs.writeFileSync(tempFile, bytes);
  fs.renameSync(tempFile, header);
  return header;
}

function compileShaders(toolchain = resolveToolchain()) {
  const shaderSourceDir = path.join(root, 'src', 'NativeCapture', 'Shaders');
  const headerPath = path.join(dir, 'PrecompiledShaders.h');
  const hash = crypto.createHash('sha256');
  hash.update('precompiled-shaders-v1\n');
  hash.update(`${toolchain.sdkVersion}\n`);

  const sourceCache = new Map();
  for (const spec of SHADER_SPECS) {
    const sourcePath = path.join(shaderSourceDir, spec.file);
    if (!sourceCache.has(sourcePath)) {
      sourceCache.set(sourcePath, fs.readFileSync(sourcePath));
    }
    hash.update(`${spec.file}|${spec.entry}|${spec.profile}|${spec.variable}|/O3\n`);
    hash.update(sourceCache.get(sourcePath));
    hash.update('\n');
  }
  const fingerprintLine = `// shader-fingerprint: ${hash.digest('hex')}`;

  if (fs.existsSync(headerPath)) {
    const existing = fs.readFileSync(headerPath, 'utf8');
    if (existing.startsWith(fingerprintLine + '\n') || existing.startsWith(fingerprintLine + '\r\n')) {
      return { headerPath, rebuilt: false };
    }
  }

  const shaderScratchDir = path.join(dir, 'shaders');
  fs.mkdirSync(shaderScratchDir, { recursive: true });

  const sections = [
    fingerprintLine,
    '// Auto-generated by build/build-native-capture.cjs via fxc.exe. Do not edit manually.',
    '#pragma once',
    '',
  ];

  for (const spec of SHADER_SPECS) {
    const sourcePath = path.join(shaderSourceDir, spec.file);
    const outFile = path.join(shaderScratchDir, `${spec.variable}.h`);
    run(toolchain.fxcExe, [
      '/nologo',
      '/T', spec.profile,
      '/E', spec.entry,
      '/O3',
      '/WX',
      '/Fh', outFile,
      '/Vn', spec.variable,
      sourcePath,
    ], { env: toolchain.env });

    const generated = fs.readFileSync(outFile, 'utf8');
    const declarationPattern = new RegExp(`const\\s+BYTE\\s+${spec.variable}\\s*\\[\\s*\\]\\s*=`);
    if (!declarationPattern.test(generated)) {
      throw new Error(`fxc output for ${spec.variable} did not contain expected array declaration`);
    }
    const normalized = generated
      .replace(/\r\n/g, '\n')
      .replace(declarationPattern, `inline constexpr unsigned char ${spec.variable}[] =`);
    sections.push(`// ${spec.file} (${spec.entry} / ${spec.profile})`);
    sections.push(normalized.trim());
    sections.push('');
    fs.rmSync(outFile, { force: true });
  }

  const tempHeader = `${headerPath}.${process.pid}.tmp`;
  fs.writeFileSync(tempHeader, sections.join('\n'), 'utf8');
  fs.renameSync(tempHeader, headerPath);
  return { headerPath, rebuilt: true };
}

async function build() {
  const toolchain = resolveToolchain();
  const identity = identityModule.prepareBuildIdentity(root);
  await ensureNvencHeader();
  compileShaders(toolchain);

  const clOut = run(toolchain.clExe, [
    '/nologo', '/c', '/std:c++20', '/O2', '/EHsc', '/MT',
    '/W4', '/WX', '/permissive-', '/utf-8', '/sdl', '/guard:cf',
    '/Zi', '/Fd' + path.join(dir, 'CaptureWorker.vc.pdb'),
    '/external:anglebrackets', '/external:W0', '/external:I', dir,
    '/Fo' + path.join(dir, 'CaptureWorker.obj'),
    path.join(root, 'src', 'NativeCapture', 'CaptureWorker.cpp'),
  ], { env: toolchain.env });
  if (clOut.trim()) console.log(clOut.trimEnd());

  const rcOut = run(toolchain.rcExe, [
    '/nologo', '/i', identity.directory,
    '/fo' + path.join(dir, 'RewindCapture.res'),
    path.join(root, 'src', 'NativeCapture', 'RewindCapture.rc'),
  ], { env: toolchain.env });
  if (rcOut.trim()) console.log(rcOut.trimEnd());

  const linkOut = run(toolchain.linkExe, [
    '/nologo', '/SUBSYSTEM:WINDOWS', '/ENTRY:wWinMainCRTStartup',
    '/INCREMENTAL:NO', '/MANIFEST:NO',
    '/DEBUG', '/PDB:' + path.join(dir, 'Rewind.CaptureWorker.pdb'),
    '/GUARD:CF', '/CETCOMPAT', '/OPT:REF', '/OPT:ICF',
    '/OUT:' + path.join(dir, 'Rewind.CaptureWorker.exe'),
    path.join(dir, 'CaptureWorker.obj'),
    path.join(dir, 'RewindCapture.res'),
    'd3d11.lib', 'dxgi.lib', 'kernel32.lib', 'user32.lib', 'shell32.lib',
    'avrt.lib', 'windowsapp.lib', 'runtimeobject.lib',
  ], { env: toolchain.env });
  if (linkOut.trim()) console.log(linkOut.trimEnd());
}

module.exports = {
  root,
  cache,
  workerCacheDir: dir,
  tmpDir,
  run,
  resolveToolchain,
  ensureNvencHeader,
  compileShaders,
  build,
};

const invokedDirectly = require.main === module;
const invokedByLegacyProductionWrapper =
  Boolean(require.main?.filename) &&
  path.resolve(require.main.filename) === path.resolve(root, 'tools', 'build-native-capture.cjs') &&
  process.argv.includes('--production');

if (invokedDirectly || invokedByLegacyProductionWrapper) {
  build().catch(error => {
    console.error(error);
    process.exitCode = 1;
  });
}
