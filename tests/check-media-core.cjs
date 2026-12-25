const fs = require('node:fs');
const path = require('node:path');
const cp = require('node:child_process');
const { resolveToolchain, run: runTool } = require('../build/build-native-capture.cjs');
const { root, cache, mediaCoreOutDir, tmpDir, build: buildMediaCore } = require('../build/build-media-core.cjs');

const sourceDir = path.join(root, 'src', 'MediaCore');
const testsDir = path.join(sourceDir, 'Tests');
const outDir = path.join(cache, 'media-core-tests');

async function runTests() {
  const built = await buildMediaCore();
  const toolchain = resolveToolchain();
  fs.mkdirSync(outDir, { recursive: true });

  const testFiles = fs.readdirSync(testsDir)
    .filter(name => name.endsWith('Tests.cpp'))
    .sort();
  if (!testFiles.length) throw new Error(`No test files matching *Tests.cpp found in ${testsDir}`);

  const ffmpegInclude = path.join(built.sdkRoot, 'include');
  const env = {
    ...toolchain.env,
    LIB: `${path.join(built.sdkRoot, 'lib')};${mediaCoreOutDir};${toolchain.env.LIB}`,
    TEMP: tmpDir,
    TMP: tmpDir,
  };

  for (const file of testFiles) {
    const name = path.basename(file, '.cpp');
    const sourcePath = path.join(testsDir, file);
    const objPath = path.join(outDir, `${name}.obj`);
    const exePath = path.join(outDir, `${name}.exe`);

    runTool(toolchain.clExe, [
      '/nologo', '/c', '/std:c++20', '/O2', '/EHsc', '/MT',
      '/W4', '/WX', '/permissive-', '/utf-8', '/sdl', '/guard:cf',
      '/external:anglebrackets', '/external:W0', '/external:I', ffmpegInclude,
      '/I', sourceDir,
      '/Fo' + objPath,
      sourcePath,
    ], { cwd: outDir, env });

    runTool(toolchain.linkExe, [
      '/nologo', '/SUBSYSTEM:CONSOLE', '/INCREMENTAL:NO', '/MANIFEST:NO',
      '/GUARD:CF', '/CETCOMPAT', '/OPT:REF', '/OPT:ICF',
      '/OUT:' + exePath,
      objPath,
      built.libPath,
      'avcodec.lib',
      'avformat.lib',
      'avutil.lib',
      'swresample.lib',
      'swscale.lib',
      'kernel32.lib',
    ], { cwd: outDir, env });

    const execution = cp.spawnSync(exePath, [], {
      cwd: outDir,
      shell: false,
      windowsHide: true,
      stdio: ['ignore', 'pipe', 'pipe'],
      timeout: 60_000,
      env: {
        ...process.env,
        PATH: `${mediaCoreOutDir};${process.env.PATH || ''}`,
        TEMP: tmpDir,
        TMP: tmpDir,
      },
    });
    if (execution.error) throw new Error(`${name} failed to launch: ${execution.error.message}`);
    if (execution.signal) throw new Error(`${name} terminated by signal ${execution.signal}`);
    if (execution.status !== 0) {
      const stderrText = execution.stderr ? execution.stderr.toString('utf8').trim() : '';
      const stdoutText = execution.stdout ? execution.stdout.toString('utf8').trim() : '';
      throw new Error(`${name} failed with exit code ${execution.status}${stderrText ? `:\n${stderrText}` : ''}${stdoutText ? `\n${stdoutText}` : ''}`);
    }
    console.log(`PASS ${name}`);
  }
}

runTests().catch(error => {
  console.error(error instanceof Error ? error.message : String(error));
  process.exitCode = 1;
});
