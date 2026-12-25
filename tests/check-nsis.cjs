const assert = require('node:assert/strict');
const fs = require('node:fs');
const path = require('node:path');
const { spawn, spawnSync } = require('node:child_process');
const { buildSetup } = require('../build/build-nsis.cjs');

const root = path.resolve(__dirname, '..');
const cache = path.join(root, '.cache', 'nsis');
fs.mkdirSync(cache, { recursive: true });
const fixture = fs.mkdtempSync(path.join(cache, 'test-'));
const payload = path.join(fixture, 'payload');
const target = path.join(fixture, 'installed');
const otherTarget = path.join(fixture, 'other-installed');
const setup = path.join(fixture, 'Rewind-QA-Setup.exe');
const uninstall = path.join(target, 'Uninstall.exe');
const product = 'Rewind NSIS QA ' + path.basename(fixture);
const regPath = 'HKCU\\Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\' + product;
const regExe = path.join(process.env.SystemRoot || 'C:\\Windows', 'System32', 'reg.exe');
const powershellExe = path.join(process.env.SystemRoot || 'C:\\Windows', 'System32', 'WindowsPowerShell', 'v1.0', 'powershell.exe');
const timer = new Int32Array(new SharedArrayBuffer(4));
let activeLocker = null;

const run = (exe, args) => spawnSync(exe, args, {
  cwd: fixture, shell: false, windowsHide: true, windowsVerbatimArguments: true, timeout: 30_000,
  env: { ...process.env, TEMP: fixture, TMP: fixture },
});

function waitForRemoval(file) {
  for (let attempt = 0; attempt < 100 && fs.existsSync(file); attempt++) Atomics.wait(timer, 0, 0, 100);
}

function acquireNonDeletableLock(filePath) {
  return new Promise((resolve, reject) => {
    const child = spawn(powershellExe, [
      '-NoProfile', '-NonInteractive', '-WindowStyle', 'Hidden',
      '-Command',
      '$s=[IO.File]::Open($env:LOCK_PATH,[IO.FileMode]::Open,[IO.FileAccess]::Read,[IO.FileShare]::Read);try{[Console]::Out.WriteLine("LOCKED");[Console]::Out.Flush();[void][Console]::In.ReadLine()}finally{$s.Dispose()}',
    ], {
      cwd: fixture,
      shell: false,
      windowsHide: true,
      stdio: ['pipe', 'pipe', 'pipe'],
      env: { ...process.env, LOCK_PATH: filePath },
    });
    activeLocker = child;
    let stdout = '';
    let stderr = '';
    let settled = false;
    const timeout = setTimeout(() => {
      if (settled) return;
      settled = true;
      try { child.kill(); } catch {}
      reject(new Error('Timed out waiting for non-deletable file lock: ' + stderr));
    }, 10_000);
    const finishError = err => {
      if (settled) return;
      settled = true;
      clearTimeout(timeout);
      if (activeLocker === child) activeLocker = null;
      reject(err);
    };
    child.on('error', finishError);
    child.stderr.on('data', chunk => { stderr += chunk.toString('utf8'); });
    child.stdout.on('data', chunk => {
      stdout += chunk.toString('utf8');
      if (!settled && stdout.includes('LOCKED')) {
        settled = true;
        clearTimeout(timeout);
        resolve({
          release() {
            return new Promise(done => {
              if (child.exitCode !== null || child.killed) {
                if (activeLocker === child) activeLocker = null;
                done();
                return;
              }
              const killTimer = setTimeout(() => {
                try { child.kill(); } catch {}
              }, 3_000);
              child.once('exit', () => {
                clearTimeout(killTimer);
                if (activeLocker === child) activeLocker = null;
                done();
              });
              try { child.stdin.end('\n'); } catch { try { child.kill(); } catch {} }
            });
          },
        });
      }
    });
    child.once('exit', code => {
      finishError(new Error(`File lock helper exited early with code ${code}: ${stderr}`));
    });
  });
}

function cleanupFixture() {
  try {
    if (activeLocker && activeLocker.exitCode === null) {
      activeLocker.kill();
      activeLocker = null;
    }
  } catch {
  }
  try {
    if (fs.existsSync(uninstall)) {
      run(uninstall, ['/S']);
      waitForRemoval(uninstall);
    }
  } catch {
  }
  try {
    fs.rmSync(fixture, { recursive: true, force: true });
  } catch {
  }
}

process.on('exit', cleanupFixture);

async function main() {
  try {
    const dataDirectory = path.join(fixture, 'Данные Rewind');
    const replayDirectory = path.join(fixture, 'Мои повторы');
    const install = (installDir = target, dataDir = dataDirectory, replayDir = replayDirectory) =>
      run(setup, ['/S', '/DATA="' + dataDir + '"', '/REPLAYS="' + replayDir + '"', '/D=' + installDir]);

    fs.mkdirSync(path.join(payload, 'capture'), { recursive: true });
    const compiler = path.resolve(process.argv[2]);
    const probe = path.join(fixture, 'probe.nsi');
    fs.mkdirSync(path.join(payload, 'ru'), { recursive: true });
    fs.writeFileSync(path.join(payload, 'ru', 'Rewind.resources.dll'), 'fixture translation');
    // Тестовый Rewind проверяет распакованный перевод при запуске внешнего установщика.
    fs.writeFileSync(probe, [
      'Unicode true', 'SilentInstall silent', 'RequestExecutionLevel user',
      'OutFile "' + path.join(payload, 'Rewind.exe') + '"',
      'Section',
      '  IfFileExists "$EXEDIR\\ru\\Rewind.resources.dll" found',
      '  SetErrorLevel 3', '  Goto done',
      'found:', '  SetErrorLevel 0',
      'done:', 'SectionEnd',
    ].join('\n'));
    const compiled = run(compiler, ['/V2', '/WX', 'probe.nsi']);
    assert.equal(compiled.status, 0, compiled.error?.message ?? compiled.stdout?.toString());
    fs.writeFileSync(path.join(payload, 'capture', 'worker.exe'), 'fixture worker');
    buildSetup(compiler, payload, setup, product);

    const bootstrap = run(setup, []);
    assert.equal(bootstrap.status, 0, bootstrap.error?.message ?? 'Setup must extract the Russian resource to the bootstrap directory');

    // Посторонняя папка с файлами должна быть отклонена без модификации.
    fs.mkdirSync(target);
    const foreign = path.join(target, 'keep.txt');
    fs.writeFileSync(foreign, 'unrelated data');
    const refused = install();
    assert.equal(refused.status, 1, refused.error?.message);
    assert.equal(fs.readFileSync(foreign, 'utf8'), 'unrelated data');
    assert.equal(fs.existsSync(path.join(target, 'Rewind.exe')), false);
    fs.unlinkSync(foreign);

    // Отклонение вложенных папок и корня диска.
    assert.equal(install(target, path.join(target, 'nested-data'), replayDirectory).status, 3, 'Nested folders must be rejected');
    const driveRoot = path.parse(target).root;
    assert.equal(install(driveRoot, dataDirectory, replayDirectory).status, 3, 'Drive root must be rejected');

    // Первая установка через файл параметров на русском языке.
    const options = path.join(fixture, 'Выбранные папки.txt');
    fs.writeFileSync(options, '\uFEFF' + [target, dataDirectory, replayDirectory, '0', 'ru', ''].join('\r\n'), 'utf16le');
    const installed = run(setup, ['/S', '/OPTIONS="' + options + '"']);
    assert.equal(installed.status, 0, installed.error?.message);

    const language = run(regExe, ['query', '"' + regPath + '"', '/v', 'InstallLanguage']);
    assert.equal(language.status, 0, 'Setup must retain its language for the uninstaller');
    assert.match(language.stdout.toString(), /0x419\b/i, 'Russian setup must select the Russian uninstaller');
    const publisher = run(regExe, ['query', '"' + regPath + '"', '/v', 'Publisher']);
    assert.equal(publisher.status, 0, 'Setup must write ARP Publisher');
    assert.match(publisher.stdout.toString(), /Rewind contributors/);
    const quietUninstall = run(regExe, ['query', '"' + regPath + '"', '/v', 'QuietUninstallString']);
    assert.equal(quietUninstall.status, 0, 'Setup must write QuietUninstallString');
    const estimatedSize = run(regExe, ['query', '"' + regPath + '"', '/v', 'EstimatedSize']);
    assert.equal(estimatedSize.status, 0, 'Setup must write EstimatedSize');

    assert.equal(fs.readFileSync(path.join(target, 'capture', 'worker.exe'), 'utf8'), 'fixture worker');
    assert.equal(fs.existsSync(path.join(target, 'install-manifest.json')), true, 'Installed copy must contain install-manifest.json');
    assert.equal(fs.readFileSync(path.join(target, 'install-paths.txt'), 'utf16le'), '\uFEFF' + dataDirectory + '\r\n' + replayDirectory + '\r\n');

    // Подготавливаем пользовательские данные, клипы и устаревший кэш mpv.
    const settings = path.join(dataDirectory, 'settings.json');
    const clip = path.join(replayDirectory, 'saved.mp4');
    fs.mkdirSync(replayDirectory, { recursive: true });
    fs.writeFileSync(clip, 'clip to preserve');
    fs.mkdirSync(path.dirname(settings), { recursive: true });
    fs.writeFileSync(settings, '{"test":true}');
    const legacyMpvCache = path.join(target, '.cache', 'video', 'mpv');
    fs.mkdirSync(legacyMpvCache, { recursive: true });
    fs.writeFileSync(path.join(legacyMpvCache, 'shader.cache'), 'old cache');

    // Установка в другую папку при уже зарегистрированной копии по-прежнему отклоняется.
    assert.equal(install(otherTarget).status, 1, 'Installing into a different folder while already registered must be refused');

    // In-place обновление в ту же папку должно пройти со статусом 0, очистить старый кэш и сохранить Data/Replays.
    assert.equal(install().status, 0, 'In-place update into the registered folder must succeed');
    assert.equal(fs.readFileSync(settings, 'utf8'), '{"test":true}');
    assert.equal(fs.readFileSync(clip, 'utf8'), 'clip to preserve');
    assert.equal(fs.existsSync(path.join(target, '.cache')), false, 'In-place update must clean legacy .cache\\video\\mpv');
    assert.equal(fs.existsSync(path.join(target, 'Rewind.exe')), true);
    assert.equal(fs.existsSync(path.join(target, 'install-manifest.json')), true);

    // P0-2: неразрешимая блокировка Rewind.exe другим процессом (без FileShare.Delete)
    // должна вернуть код 2 (CloseRunningFailed) и оставить все файлы установки нетронутыми.
    fs.mkdirSync(legacyMpvCache, { recursive: true });
    fs.writeFileSync(path.join(legacyMpvCache, 'shader.cache'), 'old cache before uninstall');
    const fileLock = await acquireNonDeletableLock(path.join(target, 'Rewind.exe'));
    try {
      const blockedUpdate = install();
      assert.equal(blockedUpdate.status, 2, 'In-place update must return 2 (CloseRunningFailed) while Rewind.exe is locked');
      assert.equal(fs.existsSync(path.join(target, 'Rewind.exe')), true, 'Locked update must not delete Rewind.exe');
      assert.equal(fs.existsSync(path.join(target, 'install-paths.txt')), true, 'Locked update must not delete install-paths.txt');
      assert.equal(fs.readFileSync(path.join(target, 'capture', 'worker.exe'), 'utf8'), 'fixture worker');
      assert.equal(fs.existsSync(path.join(target, 'install-manifest.json')), true, 'Locked update must not delete install-manifest.json');

      const blockedUninstall = run(uninstall, ['/S', '_?=' + target]);
      assert.equal(blockedUninstall.status, 2, 'Uninstaller must return 2 (CloseRunningFailed) while Rewind.exe is locked');
      assert.equal(fs.existsSync(uninstall), true, 'Locked uninstall must not remove Uninstall.exe');
      assert.equal(fs.existsSync(path.join(target, 'Rewind.exe')), true, 'Locked uninstall must not remove Rewind.exe');
      assert.equal(fs.existsSync(path.join(target, 'install-paths.txt')), true, 'Locked uninstall must not remove install-paths.txt');
      assert.equal(fs.readFileSync(path.join(target, 'capture', 'worker.exe'), 'utf8'), 'fixture worker');
      assert.equal(fs.existsSync(path.join(target, 'install-manifest.json')), true, 'Locked uninstall must not remove install-manifest.json');
      assert.equal(run(regExe, ['query', '"' + regPath + '"', '/v', 'InstallLocation']).status, 0, 'Locked uninstall must preserve ARP registration');
      assert.equal(fs.readFileSync(settings, 'utf8'), '{"test":true}');
      assert.equal(fs.readFileSync(clip, 'utf8'), 'clip to preserve');
    } finally {
      await fileLock.release();
    }

    // После снятия блокировки удаление должно завершиться с кодом 0 и очистить payload, сохранив Data и Replays.
    assert.equal(run(uninstall, ['/S']).status, 0);
    waitForRemoval(uninstall);
    assert.equal(fs.existsSync(uninstall), false);
    assert.equal(fs.existsSync(path.join(target, 'Rewind.exe')), false);
    assert.equal(fs.existsSync(path.join(target, 'capture')), false);
    assert.equal(fs.existsSync(path.join(target, 'install-manifest.json')), false);
    assert.equal(fs.existsSync(path.join(target, '.cache')), false);
    assert.equal(fs.readFileSync(settings, 'utf8'), '{"test":true}');
    assert.equal(fs.readFileSync(clip, 'utf8'), 'clip to preserve');
    assert.equal(fs.existsSync(path.join(target, 'install-paths.txt')), false);

    // Повторная установка при оставшемся устаревшем .cache\video\mpv должна пройти успешно.
    fs.mkdirSync(legacyMpvCache, { recursive: true });
    fs.writeFileSync(path.join(legacyMpvCache, 'leftover.cache'), 'leftover from old version');
    fs.writeFileSync(options, '\uFEFF' + [target, dataDirectory, replayDirectory, '0', 'en', ''].join('\r\n'), 'utf16le');
    assert.equal(run(setup, ['/S', '/OPTIONS="' + options + '"']).status, 0, 'Reinstallation must succeed with preserved data and legacy cache');
    assert.equal(fs.existsSync(path.join(target, '.cache')), false, 'Reinstallation must clean legacy .cache\\video\\mpv');
    const englishLanguage = run(regExe, ['query', '"' + regPath + '"', '/v', 'InstallLanguage']);
    assert.equal(englishLanguage.status, 0);
    assert.match(englishLanguage.stdout.toString(), /0x409\b/i, 'English setup must select the English uninstaller');

    assert.equal(run(uninstall, ['/S']).status, 0);
    waitForRemoval(uninstall);
    assert.equal(fs.existsSync(uninstall), false);
    assert.equal(fs.readFileSync(settings, 'utf8'), '{"test":true}');
    assert.equal(fs.readFileSync(clip, 'utf8'), 'clip to preserve');
    console.log('PASS NSIS: отказ для занятой/невалидной папки, установка, in-place обновление, защита от полуудаления при блокировке (P0-2), очистка .cache, удаление с сохранением Data и Replays');
  } finally {
    cleanupFixture();
  }
}

main().catch(error => {
  console.error(error);
  process.exitCode = 1;
});
