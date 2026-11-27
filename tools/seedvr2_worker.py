#!/usr/bin/env python3
"""Persistent, isolated SeedVR2 worker. stdout is newline-delimited JSON only."""
import argparse
import contextlib
import importlib.util
import json
import os
from pathlib import Path
import subprocess
import struct
import site
import sys
import time
import traceback


def bootstrap(root):
    """Activate only the self-contained application runtime."""
    if os.environ.get('NAI_SEEDVR2_BOOTSTRAPPED') == '1':
        return
    env = dict(os.environ)
    runtime = root / 'runtime'
    libraries = [runtime / 'opt/intel/oneapi/compiler/2026.2/lib',
                 runtime / 'opt/intel/oneapi/umf/1.2/lib', runtime / 'opt/intel/oneapi/tbb/2023.2/lib',
                 runtime / 'opt/intel/oneapi/tcm/1.6/lib', root / 'packages/lib', runtime / 'usr/lib']
    env.pop('PYTHONPATH', None)
    env.pop('PYTHONHOME', None)
    env.pop('VIRTUAL_ENV', None)
    env['LD_LIBRARY_PATH'] = ':'.join(str(p) for p in libraries if p.exists())
    env.update(NAI_SEEDVR2_BOOTSTRAPPED='1', PYTHONNOUSERSITE='1', ONEAPI_DEVICE_SELECTOR='level_zero:0',
               OMNI_IMAGE_XPU_TARGET='dg2', OMNIXPU_PROVIDER_BOOTSTRAP='auto',
               AIMDO_XPU_ALLOCATOR_MODE='native_hook', OMNI_ATTN_BACKEND='torch',
               UR_L0_USE_IMMEDIATE_COMMANDLISTS='1', HF_HUB_DISABLE_TELEMETRY='1', DO_NOT_TRACK='1')
    driver = runtime / 'usr/lib/libze_intel_gpu.so.1'
    if driver.exists():
        env['ZE_ENABLE_ALT_DRIVERS'] = str(driver)
    vendor = runtime / 'opencl-vendors'
    if vendor.exists():
        env['OCL_ICD_VENDORS'] = str(vendor)
        for icd in vendor.glob('*.icd'):
            icd.write_text(str(runtime / 'usr/lib/intel-opencl/libigdrcl.so') + '\n')
    hook = root / 'packages/lib/python3.13/site-packages/comfy_aimdo_xpu_runtime/_vendor/comfy_aimdo/aimdo_xpu.so'
    if hook.exists():
        env['LD_PRELOAD'] = str(hook)
    # API credentials are never passed into inference children.
    for key in list(env):
        if key in {'NAI_API_KEY'} or key.lower().endswith('_proxy'):
            env.pop(key, None)
    os.execve(sys.executable, [sys.executable, *sys.argv], env)


class XpuEngine:
    def __init__(self, root):
        site.addsitedir(str(root / 'packages/lib/python3.13/site-packages'))
        sys.path.insert(0, str(root / 'engine'))
        original_args = sys.argv
        sys.argv = [sys.argv[0], '--enable-dynamic-vram']
        import comfy.options
        comfy.options.enable_args_parsing()
        import torch
        if not torch.xpu.is_available():
            raise RuntimeError('Intel XPU unavailable; check .Data/System/Seedvr2/runtime')
        import nodes
        import folder_paths
        import comfy.model_management
        from comfy_extras.nodes_seedvr import SeedVR2Preprocess, SeedVR2Conditioning, SeedVR2PostProcessing
        sys.argv = original_args
        omni = root / 'engine/custom_nodes/ComfyUI-OmniXPU/__init__.py'
        if omni.exists():
            spec = importlib.util.spec_from_file_location('ComfyUI-OmniXPU', omni,
                                                        submodule_search_locations=[str(omni.parent)])
            module = importlib.util.module_from_spec(spec)
            sys.modules[spec.name] = module
            spec.loader.exec_module(module)
        self.root = root.resolve()
        self.torch, self.nodes, self.paths = torch, nodes, folder_paths
        self.pre, self.cond, self.post = SeedVR2Preprocess, SeedVR2Conditioning, SeedVR2PostProcessing
        self.models = None
        self.model = self.vae = None
        self.cached_input = None
        self.cached_conditioning = None
        self.device = torch.xpu.get_device_name(0)

    def run(self, job, emit):
        from PIL import Image
        import numpy as np
        torch = self.torch
        paths = (job['model'], job['vae'])
        start = time.monotonic()
        with torch.inference_mode():
            if self.models != paths:
                emit({'stage': 'Loading INT8 model and VAE'})
                self.model = self.vae = None
                self.cached_input = self.cached_conditioning = None
                for kind, file in zip(('diffusion_models', 'vae'), paths):
                    self.paths.folder_names_and_paths[kind] = ([str(Path(file).parent)], {'.safetensors', '.gguf'})
                self.model = self.nodes.UNETLoader().load_unet(Path(paths[0]).name, 'default')[0]
                self.vae = self.nodes.VAELoader().load_vae(Path(paths[1]).name)[0]
                self.models = paths
            load_seconds = time.monotonic() - start
            input_path = Path(job['input'])
            identity = (paths, str(input_path), input_path.stat().st_mtime_ns,
                        input_path.stat().st_size, job['scale'])
            reused = self.cached_input == identity
            if reused:
                pixels, latent, positive, negative, size = self.cached_conditioning
                emit({'stage': 'Reusing cached VAE conditioning'})
            else:
                source = Image.open(job['input']).convert('RGB')
                size = (source.width * job['scale'], source.height * job['scale'])
                resized = source.resize(size, Image.Resampling.LANCZOS)
                pixels = torch.from_numpy(np.array(resized).astype(np.float32) / 255.0)[None]
                emit({'stage': 'VAE encode (tiled)'})
                padded = self.pre.execute(pixels)[0]
                latent = self.nodes.VAEEncodeTiled().encode(self.vae, padded, 512, 128, 4096, 8)[0]
                positive, negative = self.cond.execute(self.model, latent)
                self.cached_input = identity
                self.cached_conditioning = (pixels, latent, positive, negative, size)
            emit({'stage': 'SeedVR2 INT8 sampling (XPU)'})
            samples = self.nodes.common_ksampler(self.model, job['seed'], 1, 1.0, 'euler', 'simple',
                                                 positive, negative, latent, denoise=1.0)[0]
            emit({'stage': 'VAE decode (tiled)'})
            decoded = self.nodes.VAEDecodeTiled().decode(self.vae, samples, 512, 128, 4096, 8)[0]
            final = self.post.execute(decoded, pixels, 'none')[0]
            torch.xpu.synchronize()
            array = (final[0].float().cpu().numpy().clip(0, 1) * 255).astype(np.uint8)
            Image.fromarray(array).save(job['output'])
        return {'ok': True, 'output': job['output'], 'device': self.device,
                'seconds': time.monotonic() - start, 'load_seconds': load_seconds,
                'width': size[0], 'height': size[1], 'backend': 'xpu', 'conditioning_cached': reused,
                'engine': 'vendored SeedVR2 + OmniXPU, standalone runtime',
                'runtime_root': str(self.root), 'python': sys.executable,
                'torch_path': self.torch.__file__,
                'external_runtime_libraries': sorted({line.split()[-1] for line in Path('/proc/self/maps').read_text().splitlines() if str(Path.home()) + '/' in line and str(self.root) + '/' not in line})}


def run_vulkan(job, executable, emit):
    command = [str(executable), '-M', 'vid_upscale', '--diffusion-model', job['model'],
               '--vae', job['vae'], '-i', job['input'], '--upscale-factor', str(job['scale']),
               '-s', str(job['seed']), '-o', job['output'], '--backend', job.get('device', 'Vulkan0'),
               '--flash-attn', 'auto', '--conv-direct', 'auto']
    start = time.monotonic()
    emit({'stage': 'SeedVR2 Vulkan / INT8 convrot'})
    subprocess.run(command, check=True, stdout=sys.stderr, stderr=sys.stderr)
    return {'ok': True, 'output': job['output'], 'seconds': time.monotonic() - start,
            'backend': 'vulkan', 'engine': 'stable-diffusion.cpp PR2300'}


def clean_copy(path):
    path = Path(path)
    data = path.read_bytes()
    output = bytearray(data[:8])
    at = 8
    while at + 12 <= len(data):
        length = struct.unpack('>I', data[at:at + 4])[0]
        if length > len(data) - at - 12:
            raise ValueError('Truncated output PNG')
        kind = data[at + 4:at + 8]
        if not (kind[0] & 32) or kind == b'tRNS':
            output.extend(data[at:at + length + 12])
        at += length + 12
        if kind == b'IEND':
            break
    clean = path.with_name(path.stem + '-clean.png')
    clean.write_bytes(output)
    return str(clean)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--environment', type=Path, required=True)
    parser.add_argument('--backend', choices=['xpu', 'vulkan'], required=True)
    parser.add_argument('--vulkan-cli', type=Path, required=True)
    args = parser.parse_args()
    if args.backend == 'xpu':
        bootstrap(args.environment)
    channel = sys.stdout
    def emit(value):
        channel.write(json.dumps(value) + '\n')
        channel.flush()
    engine = None
    for line in sys.stdin:
        try:
            job = json.loads(line)
            with contextlib.redirect_stdout(sys.stderr):
                if args.backend == 'xpu':
                    if engine is None:
                        engine = XpuEngine(args.environment)
                    result = engine.run(job, emit)
                else:
                    result = run_vulkan(job, args.vulkan_cli, emit)
            result["clean_output"] = clean_copy(job["output"])
            emit(result)
        except Exception as error:
            traceback.print_exc(file=sys.stderr)
            emit({'ok': False, 'error': str(error)})

if __name__ == '__main__':
    main()
