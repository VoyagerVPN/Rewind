const fs = require('node:fs');
const path = require('node:path');
const crypto = require('node:crypto');

const SOURCE_INCLUDE = [
  'src',
  'installer',
  'build',
  'licenses',
  'version.json',
  'LICENSE',
  'THIRD_PARTY_NOTICES.md',
  'Directory.Build.props',
];
const IGNORED_DIRS = new Set([
  '.cache', '.temp', '.lab', '.git', '.tgrep', '.codex', '.vs',
  'bin', 'obj', 'node_modules', 'tools', 'experiments', 'docs', 'NVIDIA Corporation',
]);
const compareBytes = (a, b) => (a < b ? -1 : a > b ? 1 : 0);

function isIgnoredFile(name) {
  return name === '.env' || name.startsWith('.env.') || name.startsWith('.socraticode') ||
    name.endsWith('.log') || name.endsWith('.pdb');
}

function resolveBuildDate(now) {
  if (now instanceof Date) return now;
  const epoch = process.env.SOURCE_DATE_EPOCH;
  if (epoch !== undefined && epoch !== '') {
    if (!/^\d+$/.test(epoch)) throw new Error('Invalid SOURCE_DATE_EPOCH: ' + epoch);
    return new Date(Number(epoch) * 1000);
  }
  return new Date();
}

function createBuildIdentity(root, now) {
  const buildDate = resolveBuildDate(now);
  const { version, channel } = JSON.parse(fs.readFileSync(path.join(root, 'version.json'), 'utf8'));
  if (!/^\d+\.\d+\.\d+$/.test(version) || version.split('.').some(n => Number(n) > 65535) || !/^[a-z]+$/.test(channel))
    throw new Error('Invalid Rewind version.json');
  const source = crypto.createHash('sha256');
  function hashFile(file) {
    source.update(path.relative(root, file).replaceAll('\\', '/') + '\0').update(fs.readFileSync(file)).update('\0');
  }
  function visit(directory) {
    for (const entry of fs.readdirSync(directory, { withFileTypes: true }).sort((a, b) => compareBytes(a.name, b.name))) {
      if (IGNORED_DIRS.has(entry.name)) continue;
      const file = path.join(directory, entry.name);
      if (entry.isDirectory()) visit(file);
      else if (entry.isFile() && !isIgnoredFile(entry.name)) hashFile(file);
    }
  }
  if (fs.existsSync(path.join(root, 'src'))) {
    for (const name of [...SOURCE_INCLUDE].sort(compareBytes)) {
      const target = path.join(root, name);
      if (!fs.existsSync(target)) continue;
      const stat = fs.lstatSync(target);
      if (stat.isDirectory()) visit(target);
      else if (stat.isFile()) hashFile(target);
    }
  } else {
    visit(root);
  }
  const sourceSha256 = source.digest('hex');
  const buildId = buildDate.toISOString().replace(/[-:.]/g, '');
  return {
    version,
    channel,
    buildId,
    builtUtc: buildDate.toISOString(),
    sourceSha256,
    fileVersion: version + '.0',
    informationalVersion: `${version}-${channel}.${buildId}+${sourceSha256.slice(0, 12)}`,
  };
}

function prepareBuildIdentity(root) {
  // Один идентификатор передаётся всем дочерним сборкам комплекта.
  if (process.env.REWIND_BUILD_IDENTITY) {
    const file = path.resolve(process.env.REWIND_BUILD_IDENTITY);
    const metadata = JSON.parse(fs.readFileSync(file, 'utf8'));
    return { ...metadata, directory: path.dirname(file), props: path.join(path.dirname(file), 'BuildIdentity.props') };
  }
  const metadata = createBuildIdentity(root);
  const directory = path.join(root, '.cache', 'build-identity', metadata.buildId);
  fs.mkdirSync(directory, { recursive: true });
  const file = path.join(directory, 'identity.json');
  fs.writeFileSync(file, JSON.stringify(metadata, null, 2) + '\n');
  fs.writeFileSync(path.join(directory, 'BuildIdentity.props'), `<Project><PropertyGroup><Version>${metadata.version}</Version><FileVersion>${metadata.fileVersion}</FileVersion><InformationalVersion>${metadata.informationalVersion}</InformationalVersion><IncludeSourceRevisionInInformationalVersion>false</IncludeSourceRevisionInInformationalVersion></PropertyGroup></Project>\n`);
  fs.writeFileSync(path.join(directory, 'BuildIdentity.h'), `#define REWIND_FILE_VERSION ${metadata.fileVersion.replaceAll('.', ',')}\n#define REWIND_FILE_VERSION_STRING "${metadata.fileVersion}"\n#define REWIND_PRODUCT_VERSION "${metadata.informationalVersion}"\n`);
  process.env.REWIND_BUILD_IDENTITY = file;
  return { ...metadata, directory, props: path.join(directory, 'BuildIdentity.props') };
}

module.exports = { createBuildIdentity, prepareBuildIdentity };
