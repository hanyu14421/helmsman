subdir('unit')

integration_env = environment()
integration_env.set('HELMSMAN_BIN', helmsman.full_path())

test('cli',
  find_program('integration/cli.sh'),
  args: [helmsman.full_path()],
  env: integration_env,
  timeout: 30)

test('signal-shutdown',
  find_program('integration/run-until-signal.sh'),
  args: [helmsman.full_path()],
  env: integration_env,
  timeout: 30,
  suite: 'integration')
