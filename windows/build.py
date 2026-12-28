"""Build FullBleed for Windows.

python windows/build.py            build .build/windows/FullBleed
python windows/build.py dev        build faster, without size optimization
python windows/build.py test       run the Blood tests
python windows/build.py access     open the last build and read it like a screen reader
python windows/build.py package    build, then write a portable ZIP

Blood, Clang and Cargo come from PATH, or from a .toolchain folder at the
repository root with blood/bin and llvm/bin inside.
"""
import base64
import filecmp
import os
from pathlib import Path
import re
import shutil
import struct
import subprocess
import sys
import zipfile

root = Path(__file__).resolve().parents[1]
os.chdir(root)
out = root / '.build/windows'
stage = out / 'native'
env = os.environ
env['PYTHONUTF8'] = '1'

def run(*args, cwd=root, **kw):
    subprocess.run([str(a) for a in args], cwd=cwd, env=env, check=True, **kw)

def toolchain():
    # A linked worktree shares the main checkout's toolchain.
    git = subprocess.run(['git','rev-parse','--path-format=absolute','--git-common-dir'],capture_output=True,text=True)
    homes = [root]+([Path(git.stdout.strip()).parent] if not git.returncode else [])
    paths = [h/'.toolchain'/p for h in homes for p in ('blood/bin','llvm/bin')]
    paths.append(Path.home()/'.cargo/bin')
    env['PATH'] = os.pathsep.join([str(p) for p in paths if p.is_dir()]+[env['PATH']])
    for tool in ('blood','clang','lld-link','llvm-rc','cargo','git'):
        found = shutil.which(tool,path=env['PATH'])
        if not found:
            sys.exit(f'Missing {tool}. See windows/README.md.')
        if tool in ('blood','clang'):
            env['BLOOD' if tool=='blood' else 'BLOOD_CC'] = found
    # Portable binaries by default. Set BLOOD_CPU to tune a local build.
    env.setdefault('BLOOD_CPU','x86-64')

def text(path):
    return path.read_text(encoding='utf-8').replace('\r\n','\n')

def put(path,value):
    """Leave an unchanged file alone, so Blood can reuse its cache."""
    data = value.encode() if isinstance(value,str) else value
    if not path.exists() or path.read_bytes()!=data:
        path.parent.mkdir(parents=True,exist_ok=True)
        path.write_bytes(data)

def version():
    return re.search(r'version: "([^"]+)"',text(root/'blood/package.blood'))[1]

def grammar():
    target = root/'blood/generated/syntax'
    inputs = [root/'extras/Cargo.lock',root/'extras/examples/grammars.rs',root/'blood/grammar.blood',root/'blood/highlight.blood',
        *(p for p in (root/'syntax').rglob('*') if p.is_file())]
    done = target/'rules.h'
    if done.exists() and all(p.stat().st_mtime<=done.stat().st_mtime for p in inputs):
        return
    run('cargo','fetch','--locked','--manifest-path','extras/Cargo.toml')
    run(sys.executable,'syntax/compile.py')
    target.mkdir(parents=True,exist_ok=True)
    for name in ('rules.h','tables.c'):
        shutil.copy(root/'.build/syntax'/name,target/name)

def packages():
    """Stage the locked pkg/ui with FullBleed's additions to its Blood API."""
    fetch = out/'fetch'
    put(fetch/'package.lock',text(root/'blood/package.lock'))
    put(fetch/'package.blood',re.sub(r'(?ms)^    ffi:.*?^    }}\n','',text(root/'blood/package.blood')))
    patches = [root/'linux'/f'{n}.patch' for n in ('text_fragment','surrounding','clipboard')]+[root/'windows/host.patch']
    stamp = '\n'.join(map(text,[root/'blood/package.lock',*patches,Path(__file__)]))
    if (out/'staged').exists() and text(out/'staged')==stamp:
        return
    run(env['BLOOD'],'pkg','fetch',cwd=fetch)
    cache = Path(env.get('XDG_CACHE_HOME') or env['LOCALAPPDATA'])/'blood/cache/v1/pkgs'
    lock = text(fetch/'package.lock')
    shutil.rmtree(stage/'pkg',ignore_errors=True)
    for digest,path in re.findall(r'hash: "blake3:(\w+)"\s+path: "(pkg/[^"]+)"',lock):
        shutil.copytree(cache/digest,stage/path,dirs_exist_ok=True)
    # Some upstream tests need a package outside the application's lockfile.
    for name in ('pkg/ui/package.blood','pkg/regex/package.blood'):
        put(stage/name,re.sub(r'(?m)^.*test_deps: .*"verify".*\n','',text(stage/name)))
    for name in ('pkg/ui/slab_motion_tests','pkg/ui/phase0_contract_tests','pkg/regex/fast_lit_tests','pkg/regex/regex_teddy_tests'):
        (stage/f'{name}.blood').unlink(missing_ok=True)
    # The Linux patches also change that host's C. Only take their Blood half.
    for patch in patches:
        parts = re.split(r'(?m)^(?:diff .*\n)?(?=--- a/)',text(patch))
        wanted = [p for p in parts if patch.name=='host.patch' or re.match(r'--- a/\S+\.(blood)\n',p)]
        put(out/'part.patch',''.join(p for p in wanted if p.startswith('--- a/')))
        run('git','apply','--directory=.build/windows/native','--whitespace=nowarn',out/'part.patch')
    put(out/'staged',stamp)

LIBS = ('cabinet comctl32 comdlg32 shell32 shlwapi shcore ole32 oleaut32 advapi32 user32 gdi32 '
    'windowscodecs d2d1 dwrite winhttp runtimeobject uiautomationcore d3d11 dxgi dxguid uuid').split()

# Linux supplies the desktop interface. These modules have Win32 versions.
shared = re.search(r'LINUX_SHARED := ((?:.*\\\n)*.*)',text(root/'Makefile'))[1].replace('\\','').split()
replaced = {'agent_transport','platform'}

def sources():
    app = stage/'app'
    files = {}
    for path in [root/'blood'/f'{n}.blood' for n in shared]+sorted((root/'linux').glob('*.blood')):
        if path.stem not in replaced:
            # Here the only system calls behind Libc are the agent's sockets,
            # and windows/transport.blood replaces those with named pipes.
            files[path.name] = text(path).replace('std.os.Libc','LocalPipe')
    for path in (root/'windows').glob('*.blood'):
        files[path.name] = text(path)
    for name in ('desktop.c','pipe.c','pictures.cpp','print.cpp','access.cpp'):
        files[name] = text(root/'windows'/name)
    for name in ('rules.h','tables.c'):
        files[name] = text(root/'blood/generated/syntax'/name)
    # The same generated constants as linux/palette.sh and linux/stage.sh.
    embedded = dict(linux_theme='themes/Dark.json',linux_light_theme='themes/Light.json',linux_families='site/themes/families.json',
        linux_stock='site/themes/palettes.json',linux_contrast='site/themes/contrast.json')
    palette = ['namespace fullbleed']
    for name,path in embedded.items():
        value = text(root/path).replace('\n','').replace('\\','\\\\').replace('"','\\"')
        palette.append(f'priv fn {name}() -> str {{"{value}"}}')
    files['palette.blood'] = '\n'.join(palette)+'\n'
    files['badge_art.blood'] = subprocess.check_output([sys.executable,'linux/badges.py','--plain'],env=env).decode().replace('\r\n','\n')
    art = base64.b64encode((root/'linux/fullbleed.png').read_bytes()).decode()
    files['launch_art.blood'] = f'namespace fullbleed\npriv fn launch_art() -> str {{"{art}"}}\n'
    files['package.blood'] = '''Package {
    name: "fullbleed"
    entry: "fullbleed.main"
    ffi: .Some { value: Ffi {
        symbols: ["fb_rx_*", "fb_syntax", "fb_picture_*", "fb_desktop_*"]
        windows: Link {
            c_sources: ["tables.c", "desktop.c", "pipe.c", "pictures.cpp", "print.cpp", "access.cpp"]
            c_flags: ["-DUNICODE", "-D_UNICODE", "-D_CRT_SECURE_NO_WARNINGS"]
            libs: [@LIBS@]
        }
    }}
    deps: [Dep { name: "motion" }, Dep { name: "ui", allow_ffi: true }, Dep { name: "ui.doc" }, Dep { name: "yaml" }, Dep { name: "regex" }]
}
'''.replace('@LIBS@',','.join(f'"{n}"' for n in LIBS))
    for path in app.glob('*'):
        if path.name not in files:
            path.unlink()
    for name,value in files.items():
        put(app/name,value)
    put(stage/'workspace.blood','''Workspace {
    toolchain: "0.0.25"
    members: ["pkg/abi","pkg/color","pkg/gpu","pkg/motion","pkg/yaml","pkg/regex","pkg/ui/authority","pkg/ui/doc",
        "pkg/ui/handoff","pkg/ui/render_plan","pkg/ui/tokens","pkg/ui","app"]
}
''')

def subsystem(path,value):
    """A windowed program must not flash a console, and a CLI needs one."""
    data = bytearray(path.read_bytes())
    header = struct.unpack_from('<I',data,0x3c)[0]
    assert data[header:header+4]==b'PE\0\0'
    struct.pack_into('<H',data,header+24+68,value)
    path.write_bytes(data)

def resources(path):
    """Add the icon and version details to a linked executable."""
    import ctypes
    from ctypes import wintypes
    kernel = ctypes.WinDLL('kernel32',use_last_error=True)
    kernel.BeginUpdateResourceW.restype = wintypes.HANDLE
    kernel.UpdateResourceW.argtypes = [wintypes.HANDLE,ctypes.c_void_p,ctypes.c_void_p,wintypes.WORD,ctypes.c_char_p,wintypes.DWORD]
    kernel.EndUpdateResourceW.argtypes = [wintypes.HANDLE,wintypes.BOOL]
    icon = (root/'windows/fullbleed.ico').read_bytes()
    count = struct.unpack_from('<H',icon,4)[0]
    items = []
    group = struct.pack('<HHH',0,1,count)
    for i in range(count):
        head,size,offset = struct.unpack_from('<8sII',icon,6+16*i)
        group += head+struct.pack('<IH',size,i+1)
        items.append((3,i+1,icon[offset:offset+size]))
    items.append((14,1,group))
    items.append((16,1,version_info()))
    handle = kernel.BeginUpdateResourceW(str(path),False)
    if not handle:
        raise ctypes.WinError(ctypes.get_last_error())
    for kind,name,data in items:
        if not kernel.UpdateResourceW(handle,kind,name,1033,data,len(data)):
            raise ctypes.WinError(ctypes.get_last_error())
    if not kernel.EndUpdateResourceW(handle,False):
        raise ctypes.WinError(ctypes.get_last_error())

def version_info():
    def block(key,value=b'',children=(),is_text=0,length=None):
        body = b'\0'*6+key.encode('utf-16le')+b'\0\0'
        body += b'\0'*(-len(body)%4)+value
        for child in children:
            body += b'\0'*(-len(body)%4)+child
        return struct.pack('<HHH',len(body),len(value) if length is None else length,is_text)+body[6:]
    major,minor,patch = map(int,version().split('.')[:3])
    high,low = major<<16|minor,patch<<16
    fixed = struct.pack('<13I',0xfeef04bd,0x10000,high,low,high,low,0x3f,0,0x40004,1,0,0,0)
    strings = dict(CompanyName='FullBleed',FileDescription='FullBleed',FileVersion=version(),ProductName='FullBleed',
        ProductVersion=version(),OriginalFilename='FullBleed.exe')
    rows = [block(k,(v+'\0').encode('utf-16le'),is_text=1,length=len(v)+1) for k,v in strings.items()]
    return block('VS_VERSION_INFO',fixed,[block('StringFileInfo',children=[block('040904b0',children=rows,is_text=1)],is_text=1),
        block('VarFileInfo',children=[block('Translation',struct.pack('<HH',1033,1200))],is_text=1)])

def native_test():
    program = out/'native_test.exe'
    flags = ['-DUNICODE','-D_UNICODE','-D_CRT_SECURE_NO_WARNINGS','-Wall','-Wextra','-O1','-fuse-ld=lld']
    sources = [root/'windows'/n for n in ('native_test.c','desktop.c','pipe.c','pictures.cpp')]
    run('clang',*flags,*sources,'-o',program,*(f'-l{n}' for n in LIBS))
    run(program)

def access_test():
    """Drive the built app through UI Automation with the .NET client in Windows."""
    framework = Path(os.environ['WINDIR'])/'Microsoft.NET/Framework64/v4.0.30319'
    folder = out/'access'
    shutil.rmtree(folder,ignore_errors=True)
    folder.mkdir(parents=True)
    client = folder/'access_test.exe'
    run(framework/'csc.exe','/nologo','/platform:x64','/codepage:65001',f'/lib:{framework}/WPF','/r:UIAutomationClient.dll',
        '/r:UIAutomationTypes.dll','/r:WindowsBase.dll',f'/out:{client}',root/'windows/access_test.cs')
    # A separate profile keeps the test away from a running FullBleed.
    env['FULLBLEED_CONFIG'] = str(folder/'profile')
    note = folder/'note.md'
    note.write_text('# Überschrift 🩸 eins\n\nEin Satz mit ordner_name, und mehr. '+'Dieser Absatz bricht um. '*12+
        '\n\n- Punkt e\u0301 zwei\n- drei\n',encoding='utf-8')
    app = subprocess.Popen([str(out/'FullBleed/FullBleed.exe'),str(note)])
    try:
        run(client,app.pid)
    finally:
        app.kill()

def build(fast):
    flags = ['--dev'] if fast else ['--release','--opt','z','--lto','full']
    run(env['BLOOD'],'build','fullbleed.main',*flags,'-o','../fullbleed-linked.exe',cwd=stage)
    app = out/'FullBleed'
    app.mkdir(exist_ok=True)
    linked = out/'fullbleed-linked.exe'
    resources(linked)
    # .com wins over .exe in a terminal, so "fullbleed list" gets a console.
    for name,kind in (('FullBleed.exe',2),('fullbleed.com',3)):
        shutil.copy(linked,app/name)
        subsystem(app/name,kind)
    for name in ('install.ps1','uninstall.ps1'):
        shutil.copy(root/'windows'/name,app/name)
    shutil.copy(root/'LICENSE-Blood.txt',app/'LICENSE-Blood.txt')
    shutil.copy(root/'icons/LICENSE-Material.txt',app/'LICENSE-Material.txt')
    print('Built',app)

def package():
    # Bundle notices for the grammars and artwork inside the executable.
    notices = root/'.build/ThirdParty.txt'
    run(sys.executable,'extras/notices.py',notices)
    shutil.copy(notices,out/'FullBleed/ThirdParty.txt')
    target = root/f'.build/distribution/FullBleed-{version()}-windows-x86_64.zip'
    target.parent.mkdir(parents=True,exist_ok=True)
    with zipfile.ZipFile(target,'w',zipfile.ZIP_DEFLATED,compresslevel=9) as z:
        for path in sorted((out/'FullBleed').iterdir()):
            z.write(path,f'FullBleed/{path.name}')
    print('Wrote',target)

if __name__=='__main__':
    task = sys.argv[1] if len(sys.argv)>1 else 'build'
    if sys.platform!='win32' or task not in ('stage','dev','build','test','access','package'):
        sys.exit(__doc__)
    toolchain()
    grammar()
    packages()
    sources()
    if task=='test':
        native_test()
        run(env['BLOOD'],'test','fullbleed',cwd=stage)
    if task=='access':
        access_test()
    if task in ('dev','build','package'):
        build(task=='dev')
    if task=='package':
        package()
