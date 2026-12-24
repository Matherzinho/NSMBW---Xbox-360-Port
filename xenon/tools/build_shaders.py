# build_shaders.py: xsdk's build_shaders.py with one process per core and the compiled shaders kept by their source's
# hash (~/.nsmbw-shader-cache), so adding a descriptor only compiles that one. Same command line.
import hashlib, os, pickle, sys
from multiprocessing import Pool
from pathlib import Path
T = Path(os.environ['XSDK']) / 'tools'
import importlib.util
sys.path.insert(0, str(T))
_spec = importlib.util.spec_from_file_location('xsdk_build_shaders', T / 'build_shaders.py')
B = importlib.util.module_from_spec(_spec); sys.modules['xsdk_build_shaders'] = B; _spec.loader.exec_module(B)
C = Path(__file__).resolve().parents[2] / 'build/shader-cache'
C.mkdir(parents=True, exist_ok=True)
SALT = (T / 'build_shaders.py').read_bytes()
real = B.compile_shader
def key(source): return C / hashlib.sha256(SALT + source.suffix.encode() + source.read_bytes()).hexdigest()
def one(a):
    glslang, source = a
    import tempfile
    k = key(source)
    if k.exists(): return None
    try:
        with tempfile.TemporaryDirectory() as d:
            r = real(B.spirv_of(glslang, source, Path(d)), source)
        t = k.with_suffix('.tmp%d' % os.getpid()); t.write_bytes(pickle.dumps(r)); t.rename(k)
        return None
    except (Exception, SystemExit) as e: return f'{source.name}: {e!r}'
if __name__ == '__main__':
    a = sys.argv
    g = B.find_glslang(a[a.index('--glslang') + 1], False)
    src = [Path(x) for x in a if x.endswith(('.vert', '.frag'))]
    with Pool(os.cpu_count()) as p: bad = [x for x in p.imap_unordered(one, [(g, s) for s in src], 1) if x]
    if bad: print('\n'.join(bad)); sys.exit(1)
    B.spirv_of = lambda *x: b''
    B.compile_shader = lambda spirv, source: pickle.loads(key(source).read_bytes())
    sys.exit(B.main())
