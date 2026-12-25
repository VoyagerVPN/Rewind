const crypto = require('node:crypto');
const fs = require('node:fs');
const path = require('node:path');
const { execFileSync } = require('node:child_process');
const { createManifest, verifyManifest, verifySelfContained } = require('./install-manifest.cjs');
const { prepareBuildIdentity } = require('./build-identity.cjs');
const { restoreWindowsEnvironment } = require('./windows-build-env.cjs');

const root = path.resolve(__dirname, '..');
const cache = path.join(root, '.cache');
const nsisCache = path.join(cache, 'nsis');
const EXPECTED_LIBMPV_SHA256 = '1e001191606f0926eac409464673c162f376d767a64d190184a7f0957538f633';

function run(exe, args, env) {
  execFileSync(exe, args, { cwd: root, shell: false, windowsHide: true, env, stdio: 'inherit' });
}

function nsisText(value) {
  if (/["\r\n]/.test(value)) throw new Error('Недопустимый путь для NSIS: ' + value);
  return value.replaceAll('$', () => '$$');
}

function resolveDotnet() {
  if (process.env.DOTNET_ROOT) {
    const candidate = path.join(process.env.DOTNET_ROOT, 'dotnet.exe');
    if (fs.existsSync(candidate)) return candidate;
  }
  for (const entry of (process.env.PATH || '').split(path.delimiter)) {
    const dir = entry.trim().replace(/^"|"$/g, '');
    if (!dir) continue;
    const candidate = path.join(dir, 'dotnet.exe');
    if (fs.existsSync(candidate)) return candidate;
  }
  const fallback = path.join(process.env.ProgramFiles || 'C:\\Program Files', 'dotnet', 'dotnet.exe');
  if (fs.existsSync(fallback)) return fallback;
  throw new Error('Не удалось найти dotnet.exe. Проверьте DOTNET_ROOT или PATH.');
}

function verifyLibmpvCache() {
  const mpvDir = path.join(cache, 'playback-lab', 'mpv');
  const dll = path.join(mpvDir, 'libmpv-2.dll');
  const license = path.join(mpvDir, 'LICENSE.LGPL');
  if (!fs.existsSync(dll)) throw new Error('Отсутствует обязательный файл libmpv-2.dll: ' + dll);
  if (!fs.existsSync(license)) throw new Error('Отсутствует обязательный файл LICENSE.LGPL: ' + license);
  const actual = crypto.createHash('sha256').update(fs.readFileSync(dll)).digest('hex');
  if (actual !== EXPECTED_LIBMPV_SHA256)
    throw new Error(`Несовпадение SHA-256 для libmpv-2.dll: ожидалось ${EXPECTED_LIBMPV_SHA256}, получено ${actual}`);
}

function moveSymbols(payloadDir, symbolsDir) {
  function visit(current) {
    for (const entry of fs.readdirSync(current, { withFileTypes: true })) {
      const full = path.join(current, entry.name);
      if (entry.isDirectory()) {
        visit(full);
      } else if (entry.isFile() && entry.name.toLowerCase().endsWith('.pdb')) {
        const relative = path.relative(payloadDir, full);
        const destination = path.join(symbolsDir, relative);
        fs.mkdirSync(path.dirname(destination), { recursive: true });
        fs.renameSync(full, destination);
      }
    }
  }
  visit(payloadDir);
}

function buildSetup(compiler, payload, output, product = 'Rewind', manifestMetadata = null) {
  if (!/^[A-Za-z0-9 -]+$/.test(product)) throw new Error('Недопустимое имя пакета NSIS');
  payload = path.resolve(payload);
  output = path.resolve(output);
  fs.mkdirSync(nsisCache, { recursive: true });
  const work = fs.mkdtempSync(path.join(nsisCache, 'compiler-'));
  try {
    const version = JSON.parse(fs.readFileSync(path.join(root, 'version.json'), 'utf8')).version;
    const manifest = createManifest(payload, manifestMetadata ? { ...manifestMetadata } : { version });
    verifyManifest(payload, manifest);
    if (!manifest.files.some(file => file.path === 'Rewind.exe')) throw new Error('В пакете отсутствует Rewind.exe');
    const manifestPath = path.join(payload, 'install-manifest.json');
    fs.writeFileSync(manifestPath, JSON.stringify(manifest, null, 2) + '\n');

    const copy = [];
    const bootstrap = [];
    const remove = [];
    const folders = new Set();
    for (const file of manifest.files) {
      const relative = nsisText(file.path.replaceAll('/', '\\'));
      const directory = path.win32.dirname(relative);
      const destination = directory === '.' ? '$INSTDIR' : '$INSTDIR\\' + directory;
      if (directory === '.' || (file.path.startsWith('ru/') && file.path.endsWith('.resources.dll'))) {
        const bootstrapDirectory = directory === '.' ? '$PLUGINSDIR\\ui' : '$PLUGINSDIR\\ui\\' + directory;
        bootstrap.push('SetOutPath "' + bootstrapDirectory + '"', 'File "' + nsisText(path.join(payload, file.path)) + '"', 'IfErrors uiFailed');
      }
      copy.push('SetOutPath "' + destination + '"', 'File "' + nsisText(path.join(payload, file.path)) + '"', 'IfErrors failed');
      remove.push('Delete "$INSTDIR\\' + relative + '"');
      for (let current = directory; current !== '.'; current = path.win32.dirname(current)) folders.add(current);
    }
    copy.push('SetOutPath "$INSTDIR"', 'File "' + nsisText(manifestPath) + '"', 'IfErrors failed');
    remove.push('Delete "$INSTDIR\\install-manifest.json"');

    const deletes = [...folders].sort((a, b) => b.length - a.length).map(folder => 'RMDir "$INSTDIR\\' + folder + '"');
    const copies = path.join(work, 'copy.nsh');
    const cleanup = path.join(work, 'cleanup.nsh');
    const bootstrapFiles = path.join(work, 'bootstrap.nsh');
    fs.writeFileSync(bootstrapFiles, '\uFEFF' + bootstrap.join('\r\n'));
    fs.writeFileSync(copies, '\uFEFF' + copy.join('\r\n'));
    fs.writeFileSync(cleanup, '\uFEFF' + [
      '!macro RemovePayload',
      'Delete "$INSTDIR\\install-paths.txt"',
      ...remove,
      'Push $0',
      'StrCpy $0 0',
      'IfErrors 0 +2',
      'StrCpy $0 1',
      'ClearErrors',
      'Delete "$INSTDIR\\.cache\\video\\mpv\\*.*"',
      'RMDir "$INSTDIR\\.cache\\video\\mpv"',
      'RMDir "$INSTDIR\\.cache\\video"',
      'RMDir "$INSTDIR\\.cache"',
      ...deletes,
      'ClearErrors',
      'StrCmp $0 0 +2',
      'SetErrors',
      'Pop $0',
      '!macroend',
      '!macro RemoveRegistration',
      'Delete "$INSTDIR\\Uninstall.exe"',
      'Delete "$SMPROGRAMS\\' + product + '\\Rewind.lnk"',
      'RMDir "$SMPROGRAMS\\' + product + '"',
      'Delete "$SMSTARTUP\\' + product + '.lnk"',
      'Delete "$SMSTARTUP\\' + product + ' (Setup).lnk"',
      'DeleteRegKey HKCU "Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\' + product + '"',
      'SetOutPath "$TEMP"',
      'RMDir "$INSTDIR"',
      '!macroend',
      '',
    ].join('\r\n'));

    run(path.resolve(compiler), [
      '/V3', '/WX', '/INPUTCHARSET', 'UTF8', '/DPRODUCT=' + product, '/DVERSION=' + version,
      '/DOUTPUT=' + nsisText(output),
      '/DICON=' + nsisText(path.join(root, 'src', 'ReplayUi', 'Assets', 'Rewind.ico')),
      '/DCOPY_LIST=' + nsisText(copies), '/DCLEANUP=' + nsisText(cleanup),
      '/DBOOTSTRAP_LIST=' + nsisText(bootstrapFiles),
      path.join(root, 'installer', 'rewind.nsi'),
    ], { ...process.env, TEMP: work, TMP: work });
  } finally {
    fs.rmSync(work, { recursive: true, force: true });
  }
}

function addLicenseFiles(payload, nuget, compiler) {
  const licenses = path.join(payload, 'licenses');
  fs.cpSync(path.join(root, 'licenses'), licenses, { recursive: true });
  const packageFile = (pkg, version, filename) => path.join(nuget, pkg, version, filename);
  const copy = (source, name) => fs.copyFileSync(source, path.join(licenses, name));

  const dependencies = JSON.parse(fs.readFileSync(path.join(payload, 'Rewind.deps.json'), 'utf8')).libraries;
  for (const [name, version] of Object.keys(dependencies).map(library => library.split('/'))) {
    const pkg = name.toLowerCase();
    if (pkg === 'wpf-ui' || pkg === 'wpf-ui.abstractions') {
      copy(packageFile(pkg, version, 'LICENSE.md'), name + '-LICENSE.md');
      copy(packageFile(pkg, version, 'ThirdPartyNotices.txt'), name + '-ThirdPartyNotices.txt');
    }
    if (pkg === 'system.numerics.tensors') {
      copy(packageFile(pkg, version, 'LICENSE.TXT'), 'System.Numerics.Tensors-LICENSE.txt');
      copy(packageFile(pkg, version, 'THIRD-PARTY-NOTICES.TXT'), 'System.Numerics.Tensors-ThirdPartyNotices.txt');
    }
    if (pkg === 'runtimepack.microsoft.netcore.app.runtime.win-x64') {
      const pack = pkg.slice('runtimepack.'.length);
      copy(packageFile(pack, version, 'LICENSE.TXT'), 'NET-Runtime-LICENSE.txt');
      copy(packageFile(pack, version, 'THIRD-PARTY-NOTICES.TXT'), 'NET-Runtime-ThirdPartyNotices.txt');
    }
    if (pkg === 'runtimepack.microsoft.windowsdesktop.app.runtime.win-x64') {
      const pack = pkg.slice('runtimepack.'.length);
      const license = [packageFile(pack, version, 'LICENSE'), packageFile(pack, version, 'LICENSE.TXT')].find(file => fs.existsSync(file));
      if (!license) throw new Error('Не найден файл лицензии Windows Desktop Runtime в ' + pack);
      copy(license, 'NET-Desktop-LICENSE.txt');
      const notices = packageFile(pack, version, 'THIRD-PARTY-NOTICES.TXT');
      if (fs.existsSync(notices)) copy(notices, 'NET-Desktop-ThirdPartyNotices.txt');
    }
  }
  const compilerDir = path.dirname(path.resolve(compiler));
  const copying = [path.join(compilerDir, 'COPYING'), path.join(compilerDir, '..', 'COPYING')].find(file => fs.existsSync(file));
  if (!copying) throw new Error('Не найден файл лицензии NSIS COPYING рядом с ' + compiler);
  copy(copying, 'NSIS-COPYING.txt');
}

function main(compiler) {
  if (!compiler) throw new Error('Использование: node build/build-nsis.cjs <путь к makensis.exe>');
  restoreWindowsEnvironment();
  verifyLibmpvCache();
  const dotnet = resolveDotnet();
  const identity = prepareBuildIdentity(root);
  const output = path.join(nsisCache, identity.buildId);
  const temp = path.join(cache, 'tmp');
  fs.mkdirSync(temp, { recursive: true });
  fs.mkdirSync(output, { recursive: true });
  const env = {
    ...process.env,
    REWIND_BUILD_PROPS: identity.props,
    DOTNET_CLI_HOME: path.join(cache, 'dotnet-home'),
    DOTNET_CLI_TELEMETRY_OPTOUT: '1',
    NUGET_PACKAGES: path.join(cache, 'nuget-packages'),
    NUGET_HTTP_CACHE_PATH: path.join(cache, 'nuget-http'),
    MSBUILDDISABLENODEREUSE: '1',
    TEMP: temp,
    TMP: temp,
  };
  run(process.execPath, [path.join(__dirname, 'build-native-capture.cjs')], env);
  const workerPath = path.join(cache, 'capture-worker', 'Rewind.CaptureWorker.exe');
  if (!fs.existsSync(workerPath)) throw new Error('Отсутствует собранный Rewind.CaptureWorker.exe: ' + workerPath);
  run(process.execPath, [path.join(__dirname, 'build-media-core.cjs')], env);
  const mediaCoreDll = path.join(cache, 'media-core', 'Rewind.MediaCore.dll');
  if (!fs.existsSync(mediaCoreDll)) throw new Error('Отсутствует собранный Rewind.MediaCore.dll: ' + mediaCoreDll);

  const payload = path.join(output, 'payload');
  const symbols = path.join(output, 'symbols');
  fs.rmSync(payload, { recursive: true, force: true });
  fs.rmSync(symbols, { recursive: true, force: true });
  run(dotnet, [
    'publish', 'src/ReplayUi/ReplayUi.csproj', '-c', 'Release', '-r', 'win-x64', '--self-contained', '-p:Platform=x64',
    '--configfile', 'src/ReplayUi/NuGet.Config', '--disable-build-servers',
    '--artifacts-path', path.join(cache, 'nsis', 'dotnet'), '--output', payload,
  ], env);
  moveSymbols(payload, symbols);
  const workerPdb = path.join(cache, 'capture-worker', 'Rewind.CaptureWorker.pdb');
  if (fs.existsSync(workerPdb)) {
    const workerSymbolsDir = path.join(symbols, 'capture');
    fs.mkdirSync(workerSymbolsDir, { recursive: true });
    fs.copyFileSync(workerPdb, path.join(workerSymbolsDir, 'Rewind.CaptureWorker.pdb'));
  }
  const mediaCorePdb = path.join(cache, 'media-core', 'Rewind.MediaCore.pdb');
  if (fs.existsSync(mediaCorePdb)) {
    const mediaSymbolsDir = path.join(symbols, 'media');
    fs.mkdirSync(mediaSymbolsDir, { recursive: true });
    fs.copyFileSync(mediaCorePdb, path.join(mediaSymbolsDir, 'Rewind.MediaCore.pdb'));
  }
  verifySelfContained(payload);
  for (const required of [
    'capture/Rewind.CaptureWorker.exe',
    'media/Rewind.MediaCore.dll',
    'media/avutil-61.dll',
    'media/swresample-7.dll',
    'media/swscale-10.dll',
    'media/avcodec-63.dll',
    'media/avformat-63.dll',
    'media/LICENSE.LGPL-3.0.txt',
    'mpv/libmpv-2.dll',
    'mpv/LICENSE.LGPL',
  ]) {
    if (!fs.existsSync(path.join(payload, required)))
      throw new Error('В опубликованном пакете отсутствует обязательный файл: ' + required);
  }
  for (const name of ['LICENSE', 'THIRD_PARTY_NOTICES.md']) fs.copyFileSync(path.join(root, name), path.join(payload, name));
  addLicenseFiles(payload, env.NUGET_PACKAGES, compiler);
  const setup = path.join(output, 'Rewind-Setup.exe');
  const manifestMetadata = {
    version: identity.version,
    channel: identity.channel,
    buildId: identity.buildId,
    builtUtc: identity.builtUtc,
    sourceSha256: identity.sourceSha256,
    fileVersion: identity.fileVersion,
    informationalVersion: identity.informationalVersion,
  };
  buildSetup(compiler, payload, setup, 'Rewind', manifestMetadata);
  console.log(setup);
}

if (require.main === module) main(process.argv[2]);
module.exports = { buildSetup };
