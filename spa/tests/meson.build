# Generate a compilation test for each SPA header, excluding the type-info.h
# ones which have circular dependencies and take some effort to fix.
find = find_program('find', required: false)
summary({'find (for header testing)': find.found()}, bool_yn: true, section: 'Optional programs')
if find.found()
  spa_headers = run_command(find,
                            meson.project_source_root() / 'spa' / 'include',
                            '-name', '*.h',
                            '-not', '-name', 'type-info.h',
                            '-type', 'f',
                            '-printf', '%P\n',
                            check: false)
  spa_headers_list = []
  foreach spa_header : spa_headers.stdout().split('\n')
    if spa_header.endswith('.h')  # skip empty lines
      spa_headers_list += spa_header
    endif
  endforeach

  header_include_tests += [
    { 'files': spa_headers_list, 'deps': spa_dep },
  ]
endif

test_apps = [
  ['test-ump-utils', []],
]

foreach a : test_apps
  test('spa-' + a[0],
    executable('spa-' + a[0], a[0] + '.c',
      dependencies : [ spa_dep ],
      include_directories : [configinc],
      install : installed_tests_enabled,
      install_dir : installed_tests_execdir,
    ),
    env : [
      'SPA_PLUGIN_DIR=@0@'.format(spa_dep.get_variable('plugindir')),
    ]
  )

  if installed_tests_enabled
    test_conf = configuration_data()
    test_conf.set('exec', installed_tests_execdir / 'spa-' + a[0])
    configure_file(
      input: installed_tests_template,
      output: 'spa-' + a[0] + '.test',
      install_dir: installed_tests_metadir,
      configuration: test_conf,
    )
  endif
endforeach

benchmark_apps = [
  ['stress-ringbuffer', []],
  ['benchmark-pod', []],
  ['benchmark-dict', []],
]

if sndfile_dep.found()
  benchmark_apps += [
    ['benchmark-aec', [sndfile_dep]]
  ]
endif

foreach a : benchmark_apps
  benchmark('spa-' + a[0],
    executable('spa-' + a[0], a[0] + '.c',
      dependencies : [ spa_dep, dl_lib, pthread_lib, mathlib ] + a[1],
      include_directories : [configinc],
      install : installed_tests_enabled,
      install_dir : installed_tests_execdir,
    ),
    env : [
      'SPA_PLUGIN_DIR=@0@'.format(spa_dep.get_variable('plugindir')),
    ]
  )

  if installed_tests_enabled
    test_conf = configuration_data()
    test_conf.set('exec', installed_tests_execdir / 'spa-' + a[0])
    configure_file(
      input: installed_tests_template,
      output: 'spa-' + a[0] + '.test',
      install_dir: installed_tests_metadir,
      configuration: test_conf,
    )
  endif
endforeach
