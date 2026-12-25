const fs = require('node:fs');
const path = require('node:path');
const cp = require('node:child_process');
const {
  root,
  cache,
  workerCacheDir,
  tmpDir,
  run,
  resolveToolchain,
  ensureNvencHeader,
  compileShaders,
  build,
} = require('../build/build-native-capture.cjs');

const nativeDir = path.join(root, 'src', 'NativeCapture');
const testsDir = path.join(nativeDir, 'Tests');
const outDir = path.join(cache, 'native-tests');

const TESTS = [
  { name: 'FrameTimingTests', source: 'FrameTimingTests.cpp', libs: ['kernel32.lib'] },
  { name: 'PacketQueueTests', source: 'PacketQueueTests.cpp', libs: ['kernel32.lib'] },
  { name: 'OverlayCompatibilityTests', source: 'OverlayCompatibilityTests.cpp', libs: ['d3d11.lib', 'dxgi.lib', 'kernel32.lib', 'user32.lib'] },
  { name: 'EncoderFailureTests', source: 'EncoderFailureTests.cpp', libs: ['d3d11.lib', 'kernel32.lib'] },
  { name: 'EncoderIntegrationTests', source: 'EncoderIntegrationTests.cpp', libs: ['d3d11.lib', 'kernel32.lib'] },
];

async function runTests() {
  fs.mkdirSync(outDir, { recursive: true });
  const toolchain = resolveToolchain();
  await ensureNvencHeader();
  compileShaders(toolchain);

  for (const test of TESTS) {
    const sourcePath = path.join(testsDir, test.source);
    const objPath = path.join(outDir, `${test.name}.obj`);
    const exePath = path.join(outDir, `${test.name}.exe`);

    run(toolchain.clExe, [
      '/nologo', '/c', '/std:c++20', '/O2', '/EHsc', '/MT',
      '/W4', '/WX', '/permissive-', '/utf-8', '/sdl', '/guard:cf',
      '/external:anglebrackets', '/external:W0', '/external:I', workerCacheDir,
      '/I', nativeDir,
      '/Fo' + objPath,
      sourcePath,
    ], { cwd: outDir, env: toolchain.env });

    run(toolchain.linkExe, [
      '/nologo', '/SUBSYSTEM:WINDOWS', '/ENTRY:wWinMainCRTStartup',
      '/INCREMENTAL:NO', '/MANIFEST:NO',
      '/GUARD:CF', '/CETCOMPAT', '/OPT:REF', '/OPT:ICF',
      '/OUT:' + exePath,
      objPath,
      ...test.libs,
    ], { cwd: outDir, env: toolchain.env });

    const execution = cp.spawnSync(exePath, [], {
      cwd: outDir,
      shell: false,
      windowsHide: true,
      stdio: ['ignore', 'pipe', 'pipe'],
      timeout: 60_000,
      env: { ...process.env, TEMP: tmpDir, TMP: tmpDir },
    });
    if (execution.error) throw new Error(`${test.name} failed to launch: ${execution.error.message}`);
    if (execution.signal) throw new Error(`${test.name} terminated by signal ${execution.signal}`);
    if (execution.status !== 0) {
      const stderrText = execution.stderr ? execution.stderr.toString('utf8').trim() : '';
      throw new Error(`${test.name} failed with exit code ${execution.status}${stderrText ? `:\n${stderrText}` : ''}`);
    }
    console.log(`PASS ${test.name}`);
  }

  await build();
  const workerExe = path.join(workerCacheDir, 'Rewind.CaptureWorker.exe');
  const nv12Check = cp.spawnSync(workerExe, ['--nv12-check'], {
    cwd: workerCacheDir,
    shell: false,
    windowsHide: true,
    stdio: ['ignore', 'pipe', 'pipe'],
    timeout: 60_000,
    env: { ...process.env, TEMP: tmpDir, TMP: tmpDir },
  });
  if (nv12Check.error) throw new Error(`CaptureWorker --nv12-check failed to launch: ${nv12Check.error.message}`);
  if (nv12Check.signal) throw new Error(`CaptureWorker --nv12-check terminated by signal ${nv12Check.signal}`);
  if (nv12Check.status !== 0) {
    const stderrText = nv12Check.stderr ? nv12Check.stderr.toString('utf8').trim() : '';
    const stdoutText = nv12Check.stdout ? nv12Check.stdout.toString('utf8').trim() : '';
    const details = [stderrText, stdoutText].filter(Boolean).join('\n');
    throw new Error(`CaptureWorker --nv12-check failed with exit code ${nv12Check.status}${details ? `:\n${details}` : ''}`);
  }
  const stdoutText = nv12Check.stdout ? nv12Check.stdout.toString('utf8').trim() : '';
  let report;
  try {
    report = JSON.parse(stdoutText);
  } catch (error) {
    throw new Error(`CaptureWorker --nv12-check returned invalid JSON: ${stdoutText || '(empty)'}`);
  }
  for (const key of ['nv12Color', 'afterGpuTransform', 'fusedTransformNv12', 'fusedDownscale', 'fusedRotation90', 'fusedCursor']) {
    if (report[key] !== true) {
      throw new Error(`CaptureWorker --nv12-check missing expected pass flag "${key}": ${stdoutText}`);
    }
  }
  console.log('PASS CaptureWorker --nv12-check');
}

runTests().catch(error => {
  console.error(error instanceof Error ? error.message : String(error));
  process.exitCode = 1;
});
