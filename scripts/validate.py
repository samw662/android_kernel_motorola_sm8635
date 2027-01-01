#!/usr/bin/env python3
"""CTWO build provenance and release validation entry points."""
import json
import sys
from pathlib import Path

# ---- ctwo-build-provenance.py ----
"""Record the validated native build inputs expected by the ctwo packagers."""
import argparse
import hashlib
import json
from pathlib import Path
import re
import shutil
import stat
import subprocess
import os

os.environ['GIT_OPTIONAL_LOCKS'] = '0'

FILES = ('arch/arm64/boot/Image', 'vmlinux', '.config', 'Module.symvers',
         'include/generated/utsrelease.h',
         'certs/signing_key.x509')
EXCLUDED_DIRS = {'dlkm-staging', 'wlan-staging', 'avb-development'}
BUILD_CONFIG_FILES = ('.config', 'include/config/auto.conf', 'include/generated/autoconf.h')
PIPELINE_FILES = ('build.sh', 'scripts/package.py', 'scripts/validate.py',
                  'scripts/config.json', 'scripts/ctwo-external-modules.mk')
LOCAL_FILES = frozenset(PIPELINE_FILES[:-1])
LEGACY_TEST25 = dict(zip(PIPELINE_FILES, (
    '562b49f0eb90a7e1431c99c021a8ff8c4ac1ad02b34e51ac6b5c3d6c0f48b851',
    '72a664b054f672196d3fa765577a8a6cefcbf1c5a37aa5aa72c412f2c5ad4ce5',
    'c9dd6a9a0646ac00f1a7989abc7eaaad0e6b83640ac9e5acb5c8f3b519cdc43f',
    '365deaa9238e8769eccce55e78bf05821cf56a32987afa9187c27a429b7180de',
    '12279693a067ace8f1a2e68cad5592d8d96975830d3933578afc0832c7aafda2',
)))

def sha(path):
    digest = hashlib.sha256()
    with path.open('rb') as stream:
        for chunk in iter(lambda: stream.read(1024 * 1024), b''):
            digest.update(chunk)
    return digest.hexdigest()


def identity(path):
    resolved = path.resolve(strict=True)
    return [str(resolved), sha(resolved)]

def pipeline_snapshot(root):
    return {name: sha(root / name) for name in PIPELINE_FILES}

def verify_pipeline(out, root):
    provenance = json.loads((out / 'ctwo-build-provenance.json').read_text())
    recorded = provenance['pipeline_inputs']
    manifest = out / 'ctwo-pipeline-inputs.json'
    if not manifest.is_file() or manifest.is_symlink():
        raise SystemExit('Missing or unsafe external build pipeline manifest')
    archived = json.loads(manifest.read_text())
    if recorded != archived or set(recorded) != set(PIPELINE_FILES):
        raise SystemExit('External build pipeline archive differs from provenance')
    if provenance.get('source_format') != 2 and not ('source_format' not in provenance and recorded == LEGACY_TEST25):
        raise SystemExit('Unrecognized legacy build pipeline')
    for name in ('scripts/config.json', 'scripts/ctwo-external-modules.mk'):
        if sha(root / name) != recorded[name]:
            raise SystemExit('Current build or packaging configuration differs: ' + name)
    for archived_name, source_name in (('ctwo-build-wrapper-at-build.sh', 'build.sh'),
                                       ('ctwo-config-at-build.json', 'scripts/config.json')):
        archived_path = out / archived_name
        if not archived_path.is_file() or archived_path.is_symlink() or sha(archived_path) != recorded[source_name]:
            raise SystemExit('Archived packaging input changed: ' + archived_name)
    return recorded

def run(*args, **kwargs):
    return subprocess.check_output(args, **kwargs).strip()

def stage_paths(source, output):
    """List the checkout inputs needed by rsync without hashing their contents."""
    paths = set()

    def scan(repo, prefix=b''):
        for entry in subprocess.check_output(
                ['git', '-C', str(repo), 'ls-files', '--stage', '-z']).split(b'\0'):
            if not entry:
                continue
            info, name = entry.split(b'\t', 1)
            path = repo / os.fsdecode(name)
            if info.startswith(b'160000 '):
                if not (path / '.git').exists():
                    raise SystemExit('Submodule checkout missing: ' + str(path))
                scan(path, prefix + name + b'/')
            else:
                paths.add(prefix + name)
        paths.update(prefix + name for name in subprocess.check_output(
            ['git', '-C', str(repo), 'ls-files', '-z', '--others', '--exclude-standard']
        ).split(b'\0') if name)

    scan(source)
    existing = []
    checked_dirs = set()
    for raw in sorted(paths):
        name = os.fsdecode(raw)
        if name in LOCAL_FILES:
            continue
        path = source / name
        try:
            mode = path.lstat().st_mode
        except FileNotFoundError:
            continue
        if path.parent not in checked_dirs:
            if path.parent.resolve() != path.parent:
                raise SystemExit('Source parent contains a symlink: ' + name)
            checked_dirs.add(path.parent)
        if stat.S_ISLNK(mode):
            if os.path.isabs(os.readlink(path)) or not path.resolve().is_relative_to(source):
                raise SystemExit('Source symlink escapes staging: ' + name)
        elif not stat.S_ISREG(mode):
            raise SystemExit('Unsafe source entry: ' + name)
        existing.append(raw + b'\0')
    output.write_bytes(b''.join(existing))


def job_limit(cpus, tmpfs_reserve):
    """Budget for tmpfs growth, linking and concurrent compiler processes."""
    mem = next(int(line.split()[1]) * 1024 for line in Path('/proc/meminfo').read_text().splitlines()
               if line.startswith('MemAvailable:'))
    cgroup_root = Path('/sys/fs/cgroup')
    for line in Path('/proc/self/cgroup').read_text().splitlines():
        if not line.startswith('0::'):
            continue
        group = cgroup_root / line[3:].lstrip('/')
        for directory in (group, *group.parents):
            if not directory.is_relative_to(cgroup_root):
                break
            if (directory / 'memory.max').is_file():
                for name in ('memory.max', 'memory.high'):
                    limit = (directory / name).read_text().strip()
                    if limit != 'max':
                        mem = min(mem, int(limit) - int((directory / 'memory.current').read_text()))
            if (directory / 'cpu.max').is_file():
                quota, period = (directory / 'cpu.max').read_text().split()
                if quota != 'max':
                    cpus = min(cpus, (int(quota) + int(period) - 1) // int(period))
    gib = 1024 ** 3
    return max(1, min(cpus, (mem - tmpfs_reserve - 2 * gib) // (2 * gib)))


def source_snapshot(source, staged, *, legacy_hashes=None, inventory=None):
    head = run('git', '-C', str(source), 'rev-parse', 'HEAD', text=True)
    paths, submodules = set(), {}
    dirty = False

    def scan(repo, prefix=b''):
        nonlocal dirty
        def git(*args):
            return subprocess.check_output(['git', '-C', str(repo), *args])
        dirty |= bool(git('status', '--porcelain=v1', '--untracked-files=normal', '--', '.',
                          *(':(exclude)' + name for name in sorted(LOCAL_FILES)
                            if not prefix and legacy_hashes is None)))
        for entry in git('ls-files', '--stage', '-z').split(b'\0'):
            if not entry:
                continue
            info, name = entry.split(b'\t', 1)
            rel = prefix + name
            if info.split()[0] == b'160000':
                child = repo / os.fsdecode(name)
                child_head = run('git', '-C', str(child), 'rev-parse', '--show-toplevel', text=True)
                if Path(child_head).resolve() != child.resolve():
                    raise SystemExit('Submodule checkout missing: ' + os.fsdecode(rel))
                submodules[os.fsdecode(rel)] = {
                    'head': run('git', '-C', str(child), 'rev-parse', 'HEAD', text=True),
                    'describe': run('git', '-C', str(child), 'describe', '--tags', '--always', '--dirty', text=True),
                    'commits': run('git', '-C', str(child), 'rev-list', '--count', 'HEAD', text=True),
                }
                scan(child, rel + b'/')
            else:
                if not prefix and os.fsdecode(rel) in LOCAL_FILES and legacy_hashes is None:
                    raise SystemExit('Local build infrastructure unexpectedly tracked: ' + os.fsdecode(rel))
                paths.add(rel)
        paths.update(prefix + name for name in git('ls-files', '-z', '--others', '--exclude-standard').split(b'\0')
                     if name)

    scan(source)
    digest = hashlib.sha256()
    for raw in sorted(paths):
        rel = os.fsdecode(raw)
        if legacy_hashes is None and rel in LOCAL_FILES:
            continue
        path = staged / rel
        digest.update(len(raw).to_bytes(8, 'big') + raw)
        if legacy_hashes is not None and rel in LOCAL_FILES:
            record = b'F' + bytes.fromhex(legacy_hashes[rel])
        elif path.is_symlink():
            value = os.fsencode(os.readlink(path))
            record = b'L' + len(value).to_bytes(8, 'big') + value
            if inventory is not None and not path.resolve().is_relative_to(staged):
                raise SystemExit('Source symlink escapes checkout: ' + rel)
        elif path.is_file():
            record = b'F' + bytes.fromhex(sha(path))
        elif not path.exists():
            record = b'D'
        else:
            raise SystemExit('Unexpected source entry: ' + rel)
        digest.update(record)
        if inventory is not None:
            mode = stat.S_IMODE(path.stat().st_mode) if record.startswith(b'F') else None
            inventory[rel] = [record.hex(), mode]
    return {'source_head': head, 'source_dirty': dirty,
            'source_sha256': digest.hexdigest(), 'source_submodules': submodules}


def verify_built_source(source, provenance):
    overrides = LEGACY_TEST25 if provenance.get('source_format') is None else None
    current = source_snapshot(source, source, legacy_hashes=overrides)
    if any(provenance.get(key) != value for key, value in current.items()):
        raise SystemExit('Current kernel source differs from built source')


def artifact_hashes(out):
    manifest = out / 'ctwo-artifacts.sha256'
    if not manifest.is_file() or manifest.is_symlink():
        raise SystemExit('Missing or unsafe artifact manifest')
    hashes = {}
    for line in manifest.read_text().splitlines():
        match = re.fullmatch(r'([a-f0-9]{64})  ([^\\]+)', line)
        if not match:
            raise SystemExit('Invalid artifact manifest entry: ' + line)
        digest, name = match.groups()
        rel = Path(name)
        if rel.is_absolute() or '..' in rel.parts or rel.as_posix() != name or name in hashes:
            raise SystemExit('Unsafe or duplicate artifact path: ' + name)
        path = out / rel
        if path.resolve() != path or not path.is_file() or sha(path) != digest:
            raise SystemExit('Missing or changed published artifact: ' + name)
        hashes[name] = digest
    return hashes


def verify_artifacts(out):
    hashes = artifact_hashes(out)
    required = set(FILES) | {'ctwo-build-provenance.json', 'ctwo-pipeline-inputs.json',
                            'System.map', 'scripts/sign-file', 'certs/signing_key.pem',
                            'include/config/kernel.release', 'modules.order', 'modules.builtin',
                            'modules.builtin.modinfo'}
    if required - hashes.keys():
        raise SystemExit('Incomplete artifact manifest: ' + ', '.join(sorted(required - hashes.keys())))
    provenance = json.loads((out / 'ctwo-build-provenance.json').read_text())
    if set(provenance['files']) != set(FILES) or not provenance['modules']:
        raise SystemExit('Incomplete build provenance')
    if any(hashes.get(name) != digest for name, digest in
           (provenance['files'] | provenance['modules']).items()):
        raise SystemExit('Published artifacts disagree with build provenance')
    if {name for name in hashes if name.endswith('.ko')} != provenance['modules'].keys():
        raise SystemExit('Published module inventory differs from provenance')
    return provenance


def recover_main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--out', type=Path, required=True)
    parser.add_argument('--android-version', required=True)
    args = parser.parse_args()
    from package import KERNEL_ROOT, _boot_namespace, CONFIG, overlay_tool_sources
    if args.out.is_symlink():
        raise SystemExit('Refusing symlink output')
    out = args.out.resolve()
    provenance = verify_artifacts(out)
    verify_pipeline(out, Path(__file__).resolve().parents[1])
    verify_built_source(KERNEL_ROOT, provenance)
    if provenance.get('android_version', '17') != args.android_version:
        raise SystemExit('Requested firmware version differs from the completed build')
    entry = CONFIG['firmware_inputs']['android' + args.android_version]
    _boot_namespace()['firmware_inputs'](args.android_version, Path(entry['firmware_directory']))
    if provenance.get('source_format') == 2:
        strip = Path.home() / CONFIG['toolchain_path'] / 'llvm-strip'
        if identity(strip) != provenance['packaging_llvm_strip']:
            raise SystemExit('Packaging llvm-strip differs from the completed build')
    overlay_tool_sources()
    print(f"Verified {len(provenance['modules'])} modules from {provenance['source_build_log']}")


def build_state_main():
    parser = argparse.ArgumentParser()
    parser.add_argument('mode', choices=('clean', 'incremental', 'finish'))
    for name in ('source', 'staged', 'out', 'final', 'clang'):
        parser.add_argument('--' + name, type=Path, required=True)
    parser.add_argument('--android-version', required=True)
    args = parser.parse_args()
    root = Path(__file__).resolve().parents[1]
    state = args.out.parent / 'ctwo-incremental.json'
    plan = args.out.parent / 'ctwo-build-plan.json'
    paths = args.out.parent / 'ctwo-source-paths.list'

    def save(path, document):
        pending = path.with_suffix('.new')
        pending.write_text(json.dumps(document) + '\n')
        pending.replace(path)

    def config_hashes():
        hashes = {}
        for name in BUILD_CONFIG_FILES:
            path = args.out / name
            hashes[name] = sha(path) if path.is_file() and not path.is_symlink() else None
        return hashes

    inventory = {}
    snapshot = source_snapshot(args.source, args.source, inventory=inventory)
    llvm = ('clang', 'clang++', 'ld.lld', 'llvm-ar', 'llvm-nm', 'llvm-objcopy', 'llvm-objdump',
            'llvm-readelf', 'llvm-strip')
    host = ('make', 'ccache', 'bash', 'pahole', 'pkg-config', 'openssl', 'bison', 'flex', 'perl', 'python3')
    host_paths = {name: shutil.which(name) for name in host}
    if None in host_paths.values():
        raise SystemExit('Missing build tools: ' + ', '.join(name for name in host if not host_paths[name]))
    build_inputs = {
        'android_version': args.android_version,
        'directories': [str(args.staged), str(args.out), str(args.clang)],
        'llvm': {name: identity(args.clang / name) for name in llvm},
        'host': {name: identity(Path(path)) for name, path in host_paths.items()},
        'libcrypto': run('pkg-config', '--modversion', '--cflags', '--libs', 'libcrypto', text=True),
        'environment': {key: value for key, value in sorted(os.environ.items()) if
                        key.startswith(('KBUILD_', 'KCONFIG_', 'CCACHE_', 'PKG_CONFIG_', 'LLVM')) or key in
                        {'PATH', 'ARCH', 'CROSS_COMPILE', 'SOURCE_DATE_EPOCH', 'KCFLAGS', 'KCPPFLAGS', 'KAFLAGS',
                         'LDFLAGS', 'CFLAGS', 'CPPFLAGS', 'HOSTCFLAGS', 'HOSTLDFLAGS', 'HOSTLDLIBS',
                         'CPATH', 'C_INCLUDE_PATH', 'LIBRARY_PATH', 'LD_LIBRARY_PATH', 'LD_PRELOAD', 'LANG', 'LC_ALL'}},
        'recipe': {name: sha(root / name) for name in
                   ('build.sh', 'scripts/validate.py', 'scripts/ctwo-external-modules.mk', 'scripts/config.json')},
    }
    document = {'build_inputs': build_inputs, 'source': snapshot, 'inventory': inventory}
    if args.mode == 'finish':
        expected = json.loads(plan.read_text())
        if expected['build'] != document:
            raise SystemExit('Source or build inputs changed during compilation')
        staged = {}
        source_snapshot(args.source, args.staged, inventory=staged)
        if staged != inventory:
            raise SystemExit('Staged kernel sources changed during compilation')
        document['config_sha256'] = config_hashes()
        if None in document['config_sha256'].values():
            raise SystemExit('Missing or unsafe resolved configuration')
        if expected['config_sha256'] and expected['config_sha256'] != document['config_sha256']:
            raise SystemExit('Resolved configuration changed during incremental compilation')
        document['artifacts_sha256'] = sha(args.final / 'ctwo-artifacts.sha256')
        save(state.with_suffix('.ready'), document)
        return

    changed = []
    previous_completed_ns = 0
    previous_config = {}
    if args.mode == 'incremental':
        def clean_required(reason):
            raise SystemExit(reason + '. Run a clean build before reusing Kbuild output.')

        if not state.is_file() or state.is_symlink():
            clean_required('No completed incremental build baseline')
        previous = json.loads(state.read_text())
        previous_completed_ns = state.stat().st_mtime_ns
        previous_config = previous['config_sha256']
        if previous['build_inputs'] != build_inputs:
            clean_required('Toolchain, build recipe, configuration, firmware selection or environment changed')
        if (config_hashes() != previous_config or not (args.final / 'ctwo-artifacts.sha256').is_file() or
                sha(args.final / 'ctwo-artifacts.sha256') != previous['artifacts_sha256']):
            clean_required('Resolved .config or published artifact baseline changed')
        hashes = artifact_hashes(args.final)
        for name, digest in hashes.items():
            path = args.out / name
            if path.resolve() != path or not path.is_file() or sha(path) != digest:
                clean_required('Cached build artifact changed: ' + name)
        old = previous['inventory']
        if (old.keys() != inventory.keys() or any(snapshot[key] != previous['source'][key]
                                                 for key in ('source_head', 'source_submodules'))):
            clean_required('Source paths, kernel revision or submodule metadata changed')
        staged = {}
        source_snapshot(args.source, args.staged, inventory=staged)
        if staged != old:
            clean_required('Cached source mirror changed')
        changed = [name for name, value in inventory.items() if value != old[name]]
        for name in changed:
            digest, mode = inventory[name]
            if (not digest.startswith('46') or not old[name][0].startswith('46') or old[name][1] != mode or
                    Path(name).suffix not in {'.c', '.h', '.S', '.s', '.dts', '.dtsi'} or
                    Path(name).parts[0] == 'scripts'):
                clean_required('Configuration or build structure input changed: ' + name)
        print(f'Incremental Kbuild reuse with {len(changed)} changed source files')

    paths.write_bytes(b''.join(os.fsencode(name) + b'\0' for name, (digest, _) in sorted(inventory.items())
                               if digest != '44'))
    save(plan, {'build': document, 'previous_completed_ns': previous_completed_ns,
                'changed': changed, 'config_sha256': previous_config})
    state.unlink(missing_ok=True)

def provenance_main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--source', type=Path, required=True)
    parser.add_argument('--out', type=Path, required=True)
    parser.add_argument('--build-log', type=Path)
    parser.add_argument('--snapshot', type=Path, required=True)
    parser.add_argument('--pipeline-inputs', type=Path)
    parser.add_argument('--android-version', required=True)
    parser.add_argument('--clang', type=Path, required=True)
    args = parser.parse_args()
    source, out = args.source.resolve(), args.out.resolve()
    target = out / 'ctwo-build-provenance.json'
    if target.exists() or out == source or source in out.parents:
        raise SystemExit('Refusing existing provenance or output inside source')
    snapshot = json.loads(args.snapshot.read_text())
    if source_snapshot(source, source) != snapshot:
        raise SystemExit('Source changed after staging; refusing to record build')
    pipeline = None
    if args.pipeline_inputs:
        pipeline = json.loads(args.pipeline_inputs.read_text())
        if pipeline != pipeline_snapshot(Path(__file__).resolve().parents[1]):
            raise SystemExit('External build pipeline changed during compilation')
    files = {}
    for name in FILES:
        path = out / name
        if not path.is_file() or path.is_symlink():
            raise SystemExit('Missing or unsafe build artifact: ' + name)
        files[name] = sha(path)
    uts = re.fullmatch(r'#define UTS_RELEASE "([^"]+)"\s*', (out / 'include/generated/utsrelease.h').read_text())
    if not uts or not uts.group(1).startswith('6.1.182'):
        raise SystemExit('Unexpected built kernel release')
    release = uts.group(1)
    modules = {}
    for path in out.rglob('*.ko'):
        relative = path.relative_to(out)
        if path.is_symlink() or EXCLUDED_DIRS.intersection(relative.parts) or any(part.startswith('.wlan-check.') for part in relative.parts):
            continue
        if path.name in modules:
            raise SystemExit('Duplicate build module: ' + path.name)
        vermagic = run('modinfo', '-F', 'vermagic', str(path), text=True)
        if not vermagic.startswith(release + ' '):
            raise SystemExit('Wrong module vermagic: ' + str(relative))
        modules[path.name] = (relative.as_posix(), sha(path))
    ordered = set()
    for order in out.rglob('modules.order'):
        for name in order.read_text().splitlines():
            relative = Path(name)
            if relative.is_absolute() or '..' in relative.parts or relative.suffix != '.ko':
                raise SystemExit('Unexpected modules.order entry: ' + name)
            ordered.add(relative.as_posix())
    actual = {relative for relative, _ in modules.values()}
    if not actual or ordered != actual:
        raise SystemExit('Module outputs disagree with Kbuild orders. Missing: ' +
                         str(sorted(ordered - actual)) + '; unlisted: ' + str(sorted(actual - ordered)))
    key = out / 'certs/signing_key.pem'
    if not key.is_file() or key.is_symlink() or key.stat().st_mode & 0o077:
        raise SystemExit('Private module signing key is missing or too permissive')
    public = run('openssl', 'pkey', '-in', str(key), '-pubout', '-outform', 'DER')
    pem = run('openssl', 'x509', '-inform', 'DER', '-in', str(out/'certs/signing_key.x509'), '-pubkey', '-noout')
    certificate_public = subprocess.run(['openssl', 'pkey', '-pubin', '-outform', 'DER'], input=pem, stdout=subprocess.PIPE, check=True).stdout
    if public != certificate_public:
        raise SystemExit('Private module signing key does not match build certificate')
    document = {**snapshot, 'source_format': 2, 'android_version': args.android_version,
                'packaging_llvm_strip': identity(args.clang / 'llvm-strip'),
                'source_build_log': str(args.build_log) if args.build_log else None,
                'files': files, 'modules': {path: digest for path, digest in sorted(modules.values())}}
    if pipeline is not None:
        document['pipeline_inputs'] = pipeline
    with target.open('x') as stream:
        json.dump(document, stream, indent=2)
        stream.write('\n')
    target.chmod(0o600)
    print(f'Recorded {len(modules)} modules in {target}')


# ---- ctwo-system-dlkm-gate.py ----
def _gate_namespace():
    """Validate a CTWO release against its current build and selected firmware."""
    import argparse,hashlib,json,pathlib,re,struct,subprocess,sys,tempfile
    P=pathlib.Path
    CAP={'boot':100663296,'vendor_boot':100663296,'system_dlkm':11849728,'vendor_dlkm':25669632}
    VBMETA={'16':'6390f95382c24a8d881c155df72adabf114e1158fc84075d2170630b8e63d026','17':'58c35ceefac1467e83e8cbef8e9ff6222cd34e563ed3fd22948d6a431c7519de'}
    def check(condition,message):
     if not condition:raise SystemExit(message)
    def sha(path):
     h=hashlib.sha256()
     with path.open('rb') as f:
      for chunk in iter(lambda:f.read(1048576),b''):h.update(chunk)
     return h.hexdigest()
    def output(*args):return subprocess.check_output([str(x) for x in args],text=True)
    def sha_bytes(data):return hashlib.sha256(data).hexdigest()
    def vbmeta_data(path):
     b=path.read_bytes();check(len(b)>=256 and b[:4]==b'AVB0','Invalid vbmeta header: '+str(path))
     auth=struct.unpack_from('>Q',b,12)[0];offset,size=struct.unpack_from('>QQ',b,96);start=256+auth+offset
     check(start+size<=len(b),'Invalid vbmeta descriptor bounds: '+str(path))
     return b, b[start:start+size]
    def descriptors(path):
     result={}
     for block in re.split(r'(?=    (?:Hash|Hashtree) descriptor:)',output('avbtool','info_image','--image',path)):
      part=re.search(r'Partition Name:\s+(\S+)',block)
      if not part:continue
      size=re.search(r'Image Size:\s+(\d+) bytes',block)
      digest=re.search(r'(?:Root )?Digest:\s+([0-9a-f]+)',block)
      if size and digest:result[part.group(1)]={'size':int(size.group(1)),'digest':digest.group(1)}
     return result
    def main():
     ap=argparse.ArgumentParser()
     for name in ('out','firmware','release'):ap.add_argument('--'+name,required=True)
     ap.add_argument('--vbmeta-stock',required=True,type=P)
     ap.add_argument('--android-version',required=True,choices=VBMETA)
     a=ap.parse_args();out,firmware,release=map(P,(a.out,a.firmware,a.release))
     from package import _boot_namespace, CONFIG
     helper=_boot_namespace()
     selected=helper['firmware_inputs'](a.android_version,firmware)
     layout=CONFIG['module_layout']
     prov=json.loads((out/'ctwo-build-provenance.json').read_text())
     verify_pipeline(out, P(__file__).resolve().parents[1])
     uts=re.fullmatch(r'#define UTS_RELEASE "([^"]+)"\s*',(out/'include/generated/utsrelease.h').read_text())
     check(bool(uts),'Missing built kernel release');kernel_release=uts.group(1)
     for rel,digest in prov['files'].items():check(sha(out/rel)==digest,'Current build changed: '+rel)
     for rel,digest in prov['modules'].items():check(sha(out/rel)==digest,'Current module changed: '+rel)
     check(sha(a.vbmeta_stock)==VBMETA[a.android_version] and
           str(a.vbmeta_stock.resolve())==str(P(selected['vbmeta']['path']).resolve()),
           'Selected Android vbmeta changed')
     original,orig_desc=vbmeta_data(a.vbmeta_stock);candidate,new_desc=vbmeta_data(release/'vbmeta.img')
     check(orig_desc==new_desc and len(original)==len(candidate),'Vbmeta descriptors or image size changed')
     check(struct.unpack_from('>I',candidate,28)[0]==0 and struct.unpack_from('>Q',candidate,12)[0]==0 and struct.unpack_from('>I',candidate,120)[0]==1,'Vbmeta algorithm or flags incorrect')
     check(candidate[112:120]==original[112:120] and candidate[124:128]==original[124:128],'Vbmeta rollback metadata changed')
     info=output('avbtool','info_image','--image',release/'vbmeta.img')
     check(bool(re.search(r'^Algorithm:\s+NONE\s*$',info,re.M)) and bool(re.search(r'^Flags:\s+1\s*$',info,re.M)) and bool(re.search(r'^Rollback Index:\s+31\s*$',info,re.M)),'Invalid Android 17 development vbmeta')
     sizes=selected['partition_bytes']
     for part in ('boot','vendor_boot','dtbo','system_dlkm','vendor_dlkm'):
      image=release/(part+'.img');check(image.is_file() and 0<image.stat().st_size<=sizes[part],'Partition image size mismatch: '+part)
      output('avbtool','verify_image','--image',image)
     boot=json.loads((release/'boot-manifest.json').read_text())
     dlkm=json.loads((release/'dlkm-manifest.json').read_text())
     check(boot['firmware_android_version']==a.android_version and dlkm['firmware_android_version']==a.android_version,'Mixed firmware inputs')
     check(boot['firmware_inputs']==selected['images'],'Boot firmware provenance mismatch')
     check(boot['module_names']==sorted(layout['vendor_boot']['modules']),'First-stage module policy changed')
     check(boot['module_load']==layout['vendor_boot']['load'],'First-stage load policy changed')
     with tempfile.TemporaryDirectory(prefix='ctwo-release-gate-') as temp:
      temp=P(temp);parts={}
      for part in ('system_dlkm','vendor_dlkm'):
       root=temp/part;root.mkdir()
       subprocess.run(['fsck.erofs','--extract='+str(root),str(release/(part+'.img'))],check=True,stdout=subprocess.DEVNULL)
       parts[part]=root
      sysroot=parts['system_dlkm']/'lib/modules'/kernel_release
      vroot=parts['vendor_dlkm']/'lib/modules'
      check(sysroot.is_dir() and vroot.is_dir(),'Native DLKM module roots missing')
      system={p.name:p for p in sysroot.rglob('*.ko')}
      vendor={p.name:p for p in vroot.glob('*.ko')}
      bootnames=set(boot['module_names'])
      check(set(system)==set(layout['system_dlkm']['modules']) and set(vendor)==set(layout['vendor_dlkm']['modules']),'Native DLKM partition inventory differs')
      check('moto_swap.ko' in vendor and 'zsmalloc.ko' in system and 'zsmalloc.ko' in bootnames,'Swap provider or allocator missing')
      check(not ({'zram.ko','watchdogtest.ko'} & (bootnames|system.keys()|vendor.keys())),'Excluded module staged')
      sm=(sysroot/'modules.load').read_text().splitlines();vm=(vroot/'modules.load').read_text().splitlines()
      check(sm==layout['system_dlkm']['load'] and vm==layout['vendor_dlkm']['load'],'DLKM load policy changed')
      check(any(x.endswith('/zsmalloc.ko') for x in sm) and 'moto_swap.ko' in vm,'Swap provider load order missing')
      check(boot['module_load'].index('gh_mem_notifier.ko')<boot['module_load'].index('mem_buf_dev.ko'),'First-stage mem_buf order')
      check(boot['module_load'].index('zsmalloc.ko')<boot['module_load'].index('mem_buf_dev.ko'),'First-stage zsmalloc order')
      sources={P(rel).name:out/rel for rel in prov['modules']}
      names=bootnames|system.keys()|vendor.keys()
      lookup={name.removesuffix('.ko').replace('-','_'):name for name in names}
      builtin={P(x).name.removesuffix('.ko').replace('-','_') for x in (out/'modules.builtin').read_text().splitlines()}
      cross=[]
      for name in names:
       check(name in sources,'Module absent from current build: '+name)
       check(output('modinfo','-F','vermagic',sources[name]).startswith(kernel_release+' '),'Module vermagic mismatch: '+name)
       for dep in filter(None,output('modinfo','-F','depends',sources[name]).strip().split(',')):
        key=dep.replace('-','_')
        if key in builtin:continue
        check(key in lookup,'Missing module dependency: '+name+' -> '+dep)
        provider=lookup[key]
        if name in vendor and provider in system:cross.append([name,provider])
      for part,root,modules in [('system_dlkm',sysroot,system),('vendor_dlkm',vroot,vendor)]:
       for meta in ('modules.dep','modules.alias','modules.softdep','modules.load'):
        check((root/meta).is_file(),'Missing native metadata: '+str(root/meta))
       entries={}
       for line in (root/'modules.dep').read_text().splitlines():
        left,sep,right=line.partition(':');check(bool(sep),'Malformed modules.dep: '+part)
        entries[P(left).name]={P(value).name for value in right.split()}
       check(set(entries)==set(modules),'modules.dep inventory mismatch: '+part)
       for name,deps in entries.items():check(deps.issubset(modules.keys()),'modules.dep crosses partition: '+part+' '+name)
       for name,path in modules.items():
        record=dlkm['native_modules'].get(name)
        check(bool(record) and sha(path)==record['sha256'],'Packaged module differs from current signed copy: '+name)
      bootcheck=temp/'boot';vendorcheck=temp/'vendor_boot';bootcheck.mkdir();vendorcheck.mkdir()
      check('boot image header version: 4' in output('unpack_bootimg','--boot_img',release/'boot.img','--out',bootcheck),'Boot header version')
      check('vendor boot image header version: 4' in output('unpack_bootimg','--boot_img',release/'vendor_boot.img','--out',vendorcheck),'Vendor boot header version')
      check(sha(bootcheck/'kernel')==prov['files']['arch/arm64/boot/Image'],'Boot Image differs from current build')
      tree=boot['device_trees'];built_tree=release/tree['base_dtb']['path']
      check(sha(vendorcheck/'dtb')==sha(built_tree)==tree['base_dtb']['sha256'],'Packaged merged DTB differs from source-built tree')
      check(sha(P(__file__).with_name('package.py'))==tree['merger_sha256'],'Qualcomm DT merger changed')
      for rel,digest in tree['compiled_overlay_hashes'].items():check(sha(out/rel)==digest,'Compiled DTBO source changed: '+rel)
      check(len(tree['dtbo_entries'])==7 and tree['selected_index']==3,'CTWO DTBO selection metadata changed')
      dtbo=(release/'dtbo.img').read_bytes()
      magic,total,header,entry_size,count,offset,page,version=struct.unpack_from('>8I',dtbo)
      check((magic,header,entry_size,count,offset,page,version)==(0xd7b7ab1e,32,32,7,32,4096,0),'Native DTBO table invalid')
      for row in tree['dtbo_entries']:
       i=row['index'];size,pos,ident,rev,c0,c1,c2,c3=struct.unpack_from('>8I',dtbo,offset+i*entry_size)
       check(size==row['size'] and sha_bytes(dtbo[pos:pos+size])==row['sha256'] and not any((ident,rev,c0,c1,c2,c3)),'Native DTBO entry changed: '+str(i))
      fwcheck=temp/'firmware_vendor';fwcheck.mkdir()
      output('unpack_bootimg','--boot_img',firmware/'vendor_boot.img','--out',fwcheck)
      check(sha(vendorcheck/'bootconfig')==sha(fwcheck/'bootconfig')==boot['bootconfig_sha256'],'Selected firmware bootconfig changed')
     root=descriptors(a.vbmeta_stock)
     comparison={part:{'root':root.get(part),'new':descriptors(release/(part+'.img')).get(part)}
                 for part in ('boot','vendor_boot','dtbo','system_dlkm','vendor_dlkm')}
     for row in comparison.values():row['matches']=row['root']==row['new']
     report={'status':'STRUCTURAL_VALIDATION_PASS; DEVELOPMENT_AVB_ONLY; RUNTIME_UNVERIFIED',
             'kernel_release':kernel_release,'source_head':prov['source_head'],'source_dirty':prov['source_dirty'],
             'source_sha256':prov['source_sha256'],'firmware':{'android_version':a.android_version,
             'directory':str(firmware),'images':selected['images']},
             'vbmeta':{'source':str(a.vbmeta_stock),'source_sha256':sha(a.vbmeta_stock),'algorithm':'NONE','flags':1},
             'images':{name:{'sha256':sha(release/name),'size':(release/name).stat().st_size}
                       for name in ('boot.img','vendor_boot.img','dtbo.img','system_dlkm.img','vendor_dlkm.img','vbmeta.img')},
             'module_counts':{'vendor_boot':len(bootnames),'system_dlkm':len(system),
                              'vendor_dlkm':len(vendor),'unique':len(names)},
             'device_trees':tree,'cross_partition_dependencies':cross,
             'root_vbmeta_descriptors':comparison,
             'runtime_uncertainty':'Unlocked development vbmeta does not authenticate changed images; hardware boot unverified'}
     (release/'release-validation.json').write_text(json.dumps(report,indent=2)+'\n')
     print(json.dumps({'module_counts':report['module_counts'],
                       'root_descriptor_matches':{part:row['matches'] for part,row in comparison.items()},
                       'status':report['status']},indent=2))
    return locals()


def gate_main():
    _gate_namespace()['main']()


def main():
    commands = {'provenance': provenance_main, 'gate': gate_main,
                'recover': recover_main, 'build-state': build_state_main}
    if len(sys.argv) < 2 or sys.argv[1] not in commands:
        raise SystemExit('Usage: validate.py {provenance,gate,recover,build-state} [arguments]')
    command = sys.argv[1]
    sys.argv = [f'validate.py {command}', *sys.argv[2:]]
    commands[command]()


if __name__ == '__main__':
    main()
