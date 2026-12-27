project('nvdec-compat', 'c',
  meson_version: '>=1.3',
  default_options: ['c_std=c23', 'warning_level=2', 'buildtype=debugoptimized'],
)

cc = meson.get_compiler('c')
fs = import('fs')
root = meson.project_source_root()
gpu_doc = fs.relative_to(get_option('open_gpu_doc'), root)
kernel = fs.relative_to(get_option('open_gpu_kernel_modules'), root)
nv_headers = include_directories(
  gpu_doc,
  kernel / 'src/common/sdk/nvidia/inc',
  kernel / 'kernel-open/common/inc',
  kernel / 'src/nvidia/arch/nvalloc/unix/include',
  kernel / 'src/common/unix/common/inc',
  kernel / 'src/nvidia-modeset/kapi/interface',
  kernel / 'src/nvidia-modeset/interface',
  kernel / 'kernel-open/nvidia-drm',
)
headers = include_directories('src/compat', 'src/compat/decode', 'src/common')

build_info = custom_target('build-info',
  input: 'src/compat/build_info.py',
  output: 'build_info.h',
  command: [find_program('python3'), '@INPUT@', '@OUTPUT@', root, gpu_doc, kernel],
  build_always_stale: true,
)
compat = executable('nvdec_compat',
  build_info, 'src/compat/test_runner.c',
  'src/compat/main.c',
  'src/compat/report.c',
  'src/compat/rm.c',
  'src/compat/rm_profile.c',
  'src/compat/channel.c',
  'src/compat/dmabuf.c',
  'src/compat/dmabuf_display.c',
  'src/compat/decode/codec.c',
  'src/compat/decode/mpeg2.c',
  'src/compat/decode/kepler_video.c',
  'src/compat/decode/mpeg2_kepler.c',
  'src/compat/decode/h264_kepler.c',
  'src/compat/decode/mpeg4_kepler.c',
  'src/compat/decode/vc1_kepler.c',
  'src/compat/decode/mpeg2_ts.c',
  'src/compat/decode/mpeg4.c',
  'src/compat/decode/h264.c',
  'src/compat/decode/hevc.c',
  'src/compat/decode/vc1.c',
  'src/compat/decode/vp8.c',
  'src/compat/decode/av1.c',
  'src/compat/decode/av1_grain.c',
  'src/compat/decode/av1_stream.c',
  'src/compat/decode/vp9.c',
  'src/common/av1_grain.c',
  'src/common/vp9_probs.c',
  include_directories: [headers, nv_headers],
  c_args: ['-D_GNU_SOURCE'],
  dependencies: [
    dependency('egl'),
    dependency('glesv2'),
    dependency('libdrm'),
    dependency('sdl2'),
    dependency('gstreamer-codecparsers-1.0'),
  ],
)

# Both clients share the RM mapping and NVDEC submission tracker.
trace_core = static_library('trace-core', 'src/compat/trace/rmtrace.c', 'src/compat/trace/submission.c',
  include_directories: nv_headers,
  # Interpose both open and open64 (and their mmap/openat counterparts).
  c_args: ['-U_FILE_OFFSET_BITS'],
  override_options: ['c_std=c23'],
  pic: true,
)
dl = cc.find_library('dl')
cuvid_tracer = shared_module('rmtrace-cuvid', 'src/compat/trace/cuvid.c',
  name_prefix: '', link_whole: trace_core, dependencies: dl,
)
trace_deps = [compat, cuvid_tracer]
configure_file(input: 'src/compat/trace/cuda_devices.py', output: 'cuda_devices.py', copy: true)

# Optional X11 reference tools for comparing the two driver paths.
vdpau = dependency('vdpau', required: get_option('vdpau'))
x11 = dependency('x11', required: get_option('vdpau'))
if vdpau.found() and x11.found()
  trace_deps += shared_module('rmtrace', 'src/compat/trace/vdpau.c',
    name_prefix: '', link_whole: trace_core,
    dependencies: [
      dl,
      vdpau.partial_dependency(compile_args: true, includes: true),
      x11.partial_dependency(compile_args: true, includes: true),
    ],
  )
  executable('mpeg1_vdpau_ref',
    'src/compat/trace/mpeg1_vdpau.c', 'src/compat/decode/mpeg2_ts.c',
    include_directories: [headers, nv_headers],
    dependencies: [vdpau, x11, dependency('gstreamer-codecparsers-1.0')],
    build_by_default: false,
  )
endif

# Keep the old launcher name for existing checkouts and scripts.
foreach launcher : ['trace-nvdec', 'trace-vdpau']
  custom_target(launcher,
    input: 'src/compat/trace/trace-vdpau.py',
    output: launcher,
    command: [find_program('install'), '-m', '755', '@INPUT@', '@OUTPUT@'],
    depends: trace_deps,
    build_by_default: true,
  )
endforeach

sh = find_program('sh')
run_target('compat-samples', command: [sh, files('samples/gencompat.sh'), '--av1-variants'])

profile_check = executable('check-rm-profile',
  'tests/rm_profile.c', 'src/compat/rm_profile.c',
  include_directories: [headers, nv_headers],
  c_args: ['-UNDEBUG'],
  build_by_default: false,
)
abi = executable('rm-abi', 'tests/rm_abi.c',
  include_directories: [headers, nv_headers],
  build_by_default: false,
)
egl_modifiers = executable('egl-modifiers', 'tests/egl_modifiers.c',
  c_args: ['-D_GNU_SOURCE'],
  dependencies: [
    dependency('egl'),
    dependency('libdrm'),
  ],
  build_by_default: false,
)
rm_sources = files(
  'src/va/rm/backend.c',
  'src/va/rm/channel.c',
  'src/va/rm/device.c',
  'src/va/rm/memory.c',
  'src/va/rm/profile.c',
  'src/va/rm/semaphore.c',
  'src/va/rm/transport.c',
  'src/va/drm/layout.c',
)
rm_smoke = executable('rm-smoke', 'tests/rm_smoke.c', rm_sources,
  include_directories: [include_directories('src/va', 'src/va/va', 'src/common'), headers, nv_headers],
  c_args: ['-D_GNU_SOURCE'],
  dependencies: [
    dependency('libdrm'),
    dependency('threads'),
  ],
  build_by_default: false,
)

presentation_sources = files(
  'src/va/video/plan.c',
  'src/va/video/presentation.c',
  'src/va/drm/device.c',
  'src/va/drm/dmabuf.c',
  'src/va/video/surface.c',
  'src/va/video/fence.c',
  'src/va/rm/semaphore.c',
  'src/va/rm/memory.c',
  'src/va/rm/transport.c',
  'src/va/drm/layout.c',
)

decoder_sources = files(
  'src/va/video/aux.c',
  'src/va/video/decoder.c',
  'src/va/video/input.c',
  'src/va/video/job.c',
  'src/va/video/job_worker.c',
  'src/va/video/submit.c',
  'src/va/nvdec/layout.c',
  'src/va/nvdec/nvdec.c',
  'src/va/nvdec/mspdec.c',
  'src/va/nvdec/copy.c',
  'src/va/nvdec/mpeg2_nvdec.c',
  'src/va/nvdec/mpeg4_nvdec.c',
  'src/va/nvdec/mpeg4_mspdec.c',
  'src/va/nvdec/vc1_nvdec.c',
  'src/va/nvdec/h264.c',
  'src/va/nvdec/h264_mspdec.c',
  'src/va/nvdec/h264_nvdec.c',
  'src/va/nvdec/h264_new_nvdec.c',
  'src/va/nvdec/hevc_nvdec.c',
  'src/va/nvdec/vc1_mspdec.c',
  'src/va/nvdec/mpeg2_mspdec.c',
  'src/va/nvdec/vp8_nvdec.c',
  'src/va/nvdec/vp9_nvdec.c',
  'src/va/nvdec/av1_nvdec.c',
  'src/common/vp9_probs.c',
  'src/common/av1_cdf.c',
  'src/common/av1_grain.c',
)
va_sources = files(
  'src/common/bitreader.c',
  'src/va/va/decode/bitstream.c',
  'src/va/va/decode/mpeg2.c',
  'src/va/va/decode/mpeg4.c',
  'src/va/va/decode/mpeg4_packet.c',
  'src/va/va/decode/vc1.c',
  'src/va/va/decode/h264.c',
  'src/va/va/decode/hevc.c',
  'src/va/va/decode/vp8.c',
  'src/va/va/decode/vp9.c',
  'src/va/va/decode/av1.c',
  'src/va/va/buffer.c',
  'src/va/va/context.c',
  'src/va/va/submit.c',
  'src/va/va/pool.c',
  'src/va/va/config.c',
  'src/va/va/driver.c',
  'src/va/va/export.c',
  'src/va/va/export_desc.c',
  'src/va/va/image.c',
  'src/va/va/gpu_select.c',
  'src/va/va/log.c',
  'src/va/va/quarantine.c',
  'src/va/va/surface.c',
  'src/va/va/vtable.c',
  'src/va/drm/device.c',
  'src/va/rm/backend.c',
  'src/va/rm/channel.c',
  'src/va/rm/decode_caps.c',
  'src/va/rm/device.c',
  'src/va/rm/profile.c',
) + presentation_sources + decoder_sources
rm_timeout = executable('rm-timeout', 'tests/rm_timeout.c',
  rm_sources, decoder_sources,
  'src/va/va/gpu_select.c',
  'src/va/video/surface.c', 'src/va/video/presentation.c', 'src/va/video/plan.c', 'src/va/video/fence.c',
  'src/va/drm/device.c', 'src/va/drm/dmabuf.c',
  include_directories: [include_directories('src/va', 'src/va/va', 'src/common'), headers, nv_headers],
  c_args: ['-D_GNU_SOURCE'],
  dependencies: [
    dependency('libdrm'),
    dependency('threads'),
  ],
  build_by_default: false,
)
rm_copy_local = executable('rm-copy-local', 'tests/rm_copy_local.c',
  rm_sources, 'src/va/va/gpu_select.c',
  include_directories: [include_directories('src/va', 'src/va/va', 'src/common'), headers, nv_headers],
  c_args: ['-D_GNU_SOURCE'],
  dependencies: [
    dependency('libdrm'),
    dependency('threads'),
  ],
  build_by_default: false,
)
alias_target('tools', egl_modifiers, rm_smoke, rm_timeout, rm_copy_local)
va_driver = shared_module('nvidia_drv_video', va_sources,
  include_directories: [include_directories('src/va', 'src/va/va', 'src/common'), nv_headers],
  c_args: ['-D_GNU_SOURCE'],
  dependencies: [
    dependency('libva'),
    dependency('libdrm'),
    dependency('threads'),
  ],
  name_prefix: '',
)
alias_target('va', va_driver)
test('check-rm-profile', profile_check)
test('rm-abi', abi)
test('rm-layers', executable('rm-layers',
  'tests/rm_layers.c', rm_sources, decoder_sources,
  'src/va/video/surface.c', 'src/va/video/presentation.c', 'src/va/video/plan.c', 'src/va/video/fence.c', 'src/va/drm/device.c', 'src/va/drm/dmabuf.c',
  include_directories: [include_directories('src/va', 'src/va/va', 'src/common'), headers, nv_headers],
  c_args: ['-D_GNU_SOURCE'],
  dependencies: [dependency('libdrm'), dependency('threads')],
  build_by_default: false,
))
test('va-profiles', executable('va-profiles',
  'tests/va_profiles.c', va_sources,
  include_directories: [include_directories('src/va', 'src/va/va', 'src/common'), nv_headers],
  c_args: ['-D_GNU_SOURCE'],
  dependencies: [
    dependency('libva'),
    dependency('threads'),
    dependency('libdrm'),
  ],
))
test('va-mpeg4', executable('va-mpeg4',
  'tests/va_mpeg4.c', va_sources,
  include_directories: [include_directories('src/va', 'src/va/va', 'src/common'), nv_headers],
  c_args: ['-D_GNU_SOURCE'],
  dependencies: [
    dependency('libva'),
    dependency('threads'),
    dependency('libdrm'),
  ],
))
test('va-vc1', executable('va-vc1',
  'tests/va_vc1.c', va_sources,
  include_directories: [include_directories('src/va', 'src/va/va', 'src/common'), nv_headers],
  c_args: ['-D_GNU_SOURCE'],
  dependencies: [
    dependency('libva'),
    dependency('threads'),
    dependency('libdrm'),
  ],
))
test('va-h264', executable('va-h264',
  'tests/va_h264.c', va_sources,
  include_directories: [include_directories('src/va', 'src/va/va', 'src/common'), nv_headers],
  c_args: ['-D_GNU_SOURCE'],
  dependencies: [
    dependency('libva'),
    dependency('threads'),
    dependency('libdrm'),
  ],
))
test('va-hevc', executable('va-hevc',
  'tests/va_hevc.c', va_sources,
  include_directories: [include_directories('src/va', 'src/va/va', 'src/common'), nv_headers],
  c_args: ['-D_GNU_SOURCE'],
  dependencies: [
    dependency('libva'),
    dependency('threads'),
    dependency('libdrm'),
  ],
))
test('va-vp8', executable('va-vp8',
  'tests/va_vp8.c', va_sources,
  include_directories: [include_directories('src/va', 'src/va/va', 'src/common'), nv_headers],
  c_args: ['-D_GNU_SOURCE'],
  dependencies: [
    dependency('libva'),
    dependency('threads'),
    dependency('libdrm'),
  ],
))
test('va-vp9', executable('va-vp9',
  'tests/va_vp9.c', va_sources,
  include_directories: [include_directories('src/va', 'src/va/va', 'src/common'), nv_headers],
  c_args: ['-D_GNU_SOURCE'],
  dependencies: [
    dependency('libva'),
    dependency('threads'),
    dependency('libdrm'),
  ],
))
test('va-av1', executable('va-av1',
  'tests/va_av1.c', va_sources,
  include_directories: [include_directories('src/va', 'src/va/va', 'src/common'), nv_headers],
  c_args: ['-D_GNU_SOURCE'],
  dependencies: [
    dependency('libva'),
    dependency('threads'),
    dependency('libdrm'),
  ],
))
test('bitreader', executable('bitreader',
  'tests/bitreader.c', 'src/common/bitreader.c',
  include_directories: [include_directories('src/common')],
  c_args: ['-D_GNU_SOURCE'],
))
test('va-gpu-select', executable('va-gpu-select',
  'tests/va_gpu_select.c',
  'src/va/va/gpu_select.c',
  include_directories: [include_directories('src/va', 'src/va/va', 'src/common'), nv_headers],
  c_args: ['-D_GNU_SOURCE'],
))
test('va-surfaces', executable('va-surfaces',
  'tests/va_surfaces.c',
  'src/va/va/surface.c', 'src/va/va/pool.c', presentation_sources,
  include_directories: [include_directories('src/va', 'src/va/va', 'src/common'), nv_headers],
  c_args: ['-D_GNU_SOURCE'],
  dependencies: [
    dependency('libva'),
    dependency('libdrm'),
    dependency('threads'),
  ],
))
test('va-pools', executable('va-pools',
  'tests/va_pools.c', va_sources,
  include_directories: [include_directories('src/va', 'src/va/va', 'src/common'), nv_headers],
  c_args: ['-D_GNU_SOURCE'],
  dependencies: [
    dependency('libva'),
    dependency('libdrm'),
    dependency('threads'),
  ],
))
test('va-export', executable('va-export',
  'tests/va_export.c',
  'src/va/va/export_desc.c', presentation_sources,
  include_directories: [include_directories('src/va', 'src/va/va', 'src/common'), nv_headers],
  c_args: ['-D_GNU_SOURCE'],
  dependencies: [
    dependency('libva'),
    dependency('libdrm'),
    dependency('threads'),
  ],
))
test('trace-kepler', executable('trace-kepler', 'tests/trace_kepler.c', link_with: trace_core))
test('trace-nvdec', find_program('python3'), args: files('tests/test_trace_vdpau.py'))
runner_check = executable('check-test-runner',
  'tests/test_runner.c', 'src/compat/test_runner.c',
  include_directories: headers,
  c_args: ['-UNDEBUG', '-D_GNU_SOURCE'],
  build_by_default: false,
)
test('test-runner', runner_check, timeout: 10)

va_mpeg2 = executable('va-mpeg2',
  'tests/va_mpeg2.c', 'src/compat/decode/mpeg2_ts.c', va_sources,
  include_directories: [include_directories('src/va', 'src/va/va', 'src/common'), nv_headers],
  c_args: ['-D_GNU_SOURCE'],
  dependencies: [
    dependency('libva'),
    dependency('libdrm'),
    dependency('threads'),
    dependency('gstreamer-codecparsers-1.0'),
  ],
)
test('va-mpeg2', va_mpeg2)
foreach fixture : ['mpeg2-ip', 'mpeg2-ipb']
  sample = root / 'samples/compat' / (fixture + '.ts')
  if fs.exists(sample)
    test('va-' + fixture, va_mpeg2, args: [sample])
  endif
endforeach

# Optional hardware test, run with tests/check-va-mpeg2.sh.
gbm_dep = dependency('gbm', required: false)
if gbm_dep.found()
  shared_module('va-import-client', 'tests/va_import.c',
    dependencies: [gbm_dep, dependency('libva'), dependency('libdrm'), dl],
    c_args: ['-D_GNU_SOURCE'],
    build_by_default: false,
  )
endif

gl = dependency('gl', required: false)
if gl.found()
  shared_module('va-mpeg2-egl', 'tests/va_mpeg2_egl.c',
    dependencies: [gl, dependency('egl'), dependency('libdrm'), dependency('libva'),
                   cc.find_library('dl')],
    c_args: ['-D_GNU_SOURCE'],
    build_by_default: false,
  )
  vaapi_drm = dependency('libva-drm', required: false)
  if vaapi_drm.found()
    executable('va-h264-422-egl', 'tests/va_h264_422_egl.c',
      dependencies: [gl, dependency('egl'), dependency('libdrm'), dependency('libva'),
                     vaapi_drm, dependency('gstreamer-codecparsers-1.0')],
      c_args: ['-D_GNU_SOURCE'],
      build_by_default: false,
    )
  endif
endif
