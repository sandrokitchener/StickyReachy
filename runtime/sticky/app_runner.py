"""Launch installed Pollen apps on the desktop gateway, in Pollen's apps_venv."""
import os
import runpy


def configure_launcher(manager, port):
    # Pollen 1.9.0 starts the resolved entry point as python -m <module>.
    # Route just that launch through this module. Retain Pollen's environment,
    # local app lock, process monitor, logging and shutdown handling.
    from reachy_mini.apps.sources import local_common_venv

    resolve = local_common_venv.get_app_module
    start = manager.start_app

    def entry(*args, **kwargs):
        module = resolve(*args, **kwargs)
        os.environ['STICKY_APP_ENTRY'] = module
        os.environ['STICKY_APP_PORT'] = str(port)
        return 'sticky.app_runner'

    async def launch(*args, **kwargs):
        if local_common_venv.get_app_module is not resolve:
            raise RuntimeError('Another application is starting')
        local_common_venv.get_app_module = entry
        try:
            return await start(*args, **kwargs)
        finally:
            local_common_venv.get_app_module = resolve
            os.environ.pop('STICKY_APP_ENTRY', None)
            os.environ.pop('STICKY_APP_PORT', None)

    manager.start_app = launch


def run():
    from reachy_mini import ReachyMini
    from reachy_mini.apps.app import ReachyMiniApp

    module = os.environ.pop('STICKY_APP_ENTRY')
    port = int(os.environ.pop('STICKY_APP_PORT'))
    # Apps inherit port 8000 from the SDK even on a custom daemon port.
    # Scope the override to this child and keep explicit alternate ports.
    original = ReachyMini.__init__

    def connect(self, *args, **kwargs):
        if len(args) < 3 and kwargs.get('port', 8000) == 8000:
            kwargs['port'] = port
            if len(args) < 4:
                kwargs['connection_mode'] = 'localhost_only'
        original(self, *args, **kwargs)

    ReachyMini.__init__ = connect
    probe = ReachyMiniApp._check_daemon_on_localhost
    ReachyMiniApp._check_daemon_on_localhost = staticmethod(lambda: probe(port))
    runpy.run_module(module, run_name='__main__', alter_sys=True)


if __name__ == '__main__':
    run()
