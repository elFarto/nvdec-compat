test('hardware-runner', python, args: ['-B', files('test_hardware.py')], suite: 'unit')

if 'rm' in groups
  test('rm-smoke', rm_tools[0], suite: 'rm', is_parallel: false)
  test('rm-copy-local', rm_tools[2], suite: 'rm', is_parallel: false)
endif
if 'fault' in groups
  test('rm-timeout', rm_tools[1], suite: 'fault', is_parallel: false, timeout: 90)
endif
if 'compat' not in groups and 'regression' not in groups
  subdir_done()
endif
assert(gl.found(), 'Hardware checks require GL development files')
build = meson.project_build_root()
runner = files('hardware.py')
routes = get_option('test_routes')
assert(routes.length() > 0, 'Select a test route')
cadence_deps = []
if 'regression' in groups
  env_program = find_program('env')
  assert(vaapi_drm.found(), 'H.264 regression requires libva-drm')
  avutil = dependency('libavutil', required: false)
  ffmpeg_include = run_command(python, '-c', 'import os; print(os.getenv("FFMPEG_INCLUDE", ""))', check: true).stdout().strip()
  if ffmpeg_include != ''
    cadence_deps += [shared_module('va-cadence', 'va_cadence.c',
      c_args: ['-I' + ffmpeg_include], dependencies: dl, build_by_default: false)]
  elif avutil.found()
    cadence_deps += [shared_module('va-cadence', 'va_cadence.c',
      dependencies: [avutil, dl], build_by_default: false)]
  else
    warning('Field cadence checks disabled because libavutil headers are missing')
  endif
endif
foreach selection : routes
  parts = selection.split('+')
  route = parts[0]
  assert(parts.length() == 1 or (parts.length() == 2 and parts[1] == 'linear'), 'Invalid route ' + selection)
  assert(route.split('@').length() == 2, 'Expected minor@node, got ' + route)
  gpu = route.split('@')[0]
  assert(gpu == 'auto' or gpu.to_int() >= 0, 'Invalid NVIDIA minor')
  assert(route.split('@')[1].to_int() > 0, 'Invalid DRM node')
  node = '/dev/dri/renderD' + route.split('@')[1]
  suffix = routes.length() > 1 ? '-' + selection : ''
  settings = environment()
  settings.set('NV_TEST_MEDIA', build / 'tests/fixtures')
  if cadence_deps.length() > 0
    settings.set('NV_TEST_CADENCE_MODULE', cadence_deps[0].full_path())
  endif
  if gpu != 'auto'
    settings.set('NVD_GPU', gpu)
  endif
  if parts.length() == 2
    settings.set('NV_TEST_LINEAR', '1')
  endif

  foreach row : catalog
    fields = row.split()
    name = fields[0]
    id = name.split('.')[0]
    codec = id.split('-')[0]
    cases = []
    if 'compat' in groups and fields[1] == 'compat'
      cases += [['compat', codec == 'mpeg2' ? 'export' : 'egl']]
    endif
    if 'regression' in groups
      if codec in ['vp9', 'av1', 'mpeg2']
        cases += [['regression', 'egl']]
      endif
      if codec == 'mpeg2'
        cases += [['regression', 'padded'], ['regression', 'mixed']]
      endif
      if id in ['vp9-inter', 'vp9-tiles-4x4-10bit', 'vp9-tiles-1x4-12bit', 'av1-inter-8bit']
        cases += [['regression', 'split']]
      elif id in ['vp9-intra-only-reference-384x216', 'vp9-larger-last']
        cases += [['regression', 'split'], ['regression', 'single']]
        if id == 'vp9-intra-only-reference-384x216'
          cases += [['regression', 'pending'], ['regression', 'pending-split']]
        endif
      endif
      if id in ['h264-ip', 'hevc-ip', 'av1-inter-8bit', 'vp9-inter-10bit', 'vp9-inter-12bit']
        cases += [['image', 'image'], ['import', 'import-export']]
        if fields[2] == 'nv12'
          cases += [['import', 'import-gbm']]
        endif
      endif
      if id == 'av1-key-10bit'
        cases += [['image', 'image']]
      elif id == 'av1-inter-8bit'
        cases += [['image', 'image-split']]
      elif id == 'h264-ip'
        cases += [['import', 'import-split'], ['import', 'import-separate']]
      endif
    endif
    foreach item : cases
      kind = item[0]
      mode = item[1]
      group = kind == 'compat' ? 'compat' : 'regression'
      tag = kind in ['image', 'import'] ? kind : codec
      deps = [va_driver]
      if kind == 'import'
        assert(gbm_dep.found(), 'Import checks require GBM')
        deps += import_client
      elif kind != 'image' and mode != 'export'
        deps += egl_client
      endif
      inputs = [media[name]]
      if mode != 'export'
        inputs += references[name]
      endif
      test(group + '-' + id + '-' + mode + suffix, python,
        args: ['-B', runner, route, va_driver.full_path(), mode, inputs],
        depends: deps, env: settings, is_parallel: false, timeout: 120,
        suite: [group, group + '-' + tag, tag, selection])
    endforeach
  endforeach
  # These checks still have procedural fixture generators and custom
  # comparisons. Meson owns the builds, routes, timeouts and group results.
  if 'regression' in groups
    foreach check, inputs : {
      'mpeg2-tools': [], 'mpeg2-recovery': [],
      'mpeg4': ['mpeg4-ip.m4v', 'mpeg4-ipb.m4v'], 'mpeg4-tools': [],
      'vc1': [], 'vc1-refs': [], 'vp8': ['vp8-ip.ivf'],
      'h264': ['h264-ip.h264'], 'hevc': ['hevc-ip.hevc'], 'av1': [],
    }
      codec = check.split('-')[0]
      deps = [va_driver, egl_client]
      foreach input : inputs
        deps += media[input]
      endforeach
      if check == 'h264'
        deps += h264_client
      endif
      if check in ['mpeg2-tools', 'h264', 'vc1'] and cadence_deps.length() > 0
        deps += cadence_deps
      endif
      if check == 'mpeg2-recovery'
        program = python
        args = [files('check-va-mpeg2-recovery.py'), build, node, gpu, build / ('mpeg2-recovery' + suffix)]
      else
        program = bash
        args = [files('check-va-' + check + '.sh'), build, node]
      endif
      if gpu == 'auto'
        args = ['-u', 'NVD_GPU', program.full_path()] + args
        program = env_program
      endif
      test('regression-' + check + suffix, program, args: args, depends: deps,
        env: settings, is_parallel: false, timeout: 900,
        suite: ['regression', 'regression-' + codec, codec, selection])
    endforeach
  endif
endforeach
