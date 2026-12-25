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
}

runTests().catch(error => {
  console.error(error instanceof Error ? error.message : String(error));
  process.exitCode = 1;
});
