default_exts = ['c']

if have_cpp
  default_exts += [ 'cpp' ]
endif

foreach headers : header_include_tests
  prefix = headers.get('prefix', '')
  deps = headers.get('deps', [])
  exts = headers.get('exts', default_exts)

  foreach h : headers.get('files')
    h = prefix / h

    foreach ext : exts
      executable(
        'include-test-@0@-@1@'.format(h.underscorify(), ext),
        sources: configure_file(
          input: 'template.in',
          output: 'include-test-@0@.@1@'.format(h.underscorify(), ext),
          configuration: {
            'INCLUDE': h,
          }),
        dependencies: deps,
        install: false)
      endforeach
  endforeach
endforeach
