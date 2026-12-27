python = find_program('python3')
runner = files('playback.py')
samples = get_option('playback_samples')
if samples == ['all']
  samples = run_command(python, runner, '--list', meson.project_build_root(), check: true).stdout().strip().split()
  assert(samples.length() > 0, 'Generate playback-samples before configuring playback_samples=all')
endif

foreach app : get_option('playback_apps')
  foreach route : get_option('playback_routes')
    foreach variant : get_option('playback_envs')
      # Chrome and Chromium share the single-object Vulkan import path.
      settings = variant.split('+')
      if app == 'chrome' and 'NVD_SPLIT_PLANES=1' in settings
        continue
      endif
      label = settings[0]
      foreach sample : samples
        name = '-'.join([app, route, label, sample])
        test(name, python,
          args: runner + [app, route, variant, sample, va_driver.full_path()],
          depends: va_driver,
          suite: ['playback', app, route, label, sample.split('-')[0]],
          is_parallel: false,
          timeout: 90,
        )
      endforeach
    endforeach
  endforeach
endforeach
