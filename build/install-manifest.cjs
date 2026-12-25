const fs = require('node:fs');
const path = require('node:path');
const crypto = require('node:crypto');

const compareBytes = (a, b) => (a < b ? -1 : a > b ? 1 : 0);
const CREATE_SKIP_ROOT = new Set(['Data', '.cache', 'install-manifest.json']);
const VERIFY_SKIP_ROOT = new Set(['Data', '.cache', 'install-manifest.json', 'install-paths.txt', 'Uninstall.exe']);
const digest = file => crypto.createHash('sha256').update(fs.readFileSync(file)).digest('hex');

function createManifest(directory, identity) {
  const files = [];
  function visit(current) {
    for (const entry of fs.readdirSync(current, { withFileTypes: true }).sort((a, b) => compareBytes(a.name, b.name))) {
      if (current === directory && CREATE_SKIP_ROOT.has(entry.name)) continue;
      const file = path.join(current, entry.name);
      if (entry.isDirectory()) visit(file);
      else if (entry.isFile()) files.push({ path: path.relative(directory, file).replaceAll('\\', '/'), sha256: digest(file), bytes: fs.statSync(file).size });
    }
  }
  visit(directory);
  return { schema: 1, ...identity, files };
}

function verifyManifest(directory, manifest) {
  const expected = new Set();
  for (const entry of manifest.files) {
    if (path.isAbsolute(entry.path) || entry.path.includes('\\') || entry.path.split('/').some(part => ['..', '', 'Data', '.cache'].includes(part)))
      throw new Error('Unsafe manifest path: ' + entry.path);
    if (expected.has(entry.path)) throw new Error('Duplicate manifest path: ' + entry.path);
    expected.add(entry.path);
    const file = path.join(directory, entry.path);
    if (!fs.existsSync(file) || !fs.statSync(file).isFile() || digest(file) !== entry.sha256)
      throw new Error('Installation mismatch: ' + entry.path);
  }
  function checkUnexpected(current) {
    for (const entry of fs.readdirSync(current, { withFileTypes: true }).sort((a, b) => compareBytes(a.name, b.name))) {
      if (current === directory && VERIFY_SKIP_ROOT.has(entry.name)) continue;
      const file = path.join(current, entry.name);
      if (entry.isDirectory()) checkUnexpected(file);
      else if (entry.isFile()) {
        const relative = path.relative(directory, file).replaceAll('\\', '/');
        if (!expected.has(relative)) throw new Error('Unexpected installation file: ' + relative);
      }
    }
  }
  checkUnexpected(directory);
}

function verifySelfContained(directory) {
  const config = JSON.parse(fs.readFileSync(path.join(directory, 'Rewind.runtimeconfig.json'), 'utf8')).runtimeOptions;
  const names = new Set((config.includedFrameworks || []).map(item => item.name));
  if (config.framework || config.frameworks || !names.has('Microsoft.NETCore.App') || !names.has('Microsoft.WindowsDesktop.App') ||
      !['hostfxr.dll', 'hostpolicy.dll', 'coreclr.dll'].every(name => fs.existsSync(path.join(directory, name))))
    throw new Error('Installation requires a complete self-contained runtime.');
}

module.exports = { createManifest, verifyManifest, verifySelfContained };
