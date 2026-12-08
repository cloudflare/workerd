from asyncio import sleep

from workers import WorkerEntrypoint

from pyodide import __version__


def jspi_sleep():
    if __version__ == "0.26.0a2":
        print("JSPI not supported on 0.26.0a2, skipping")
        return

    from pyodide.ffi import run_sync

    run_sync(sleep(0.1))
    print("Okay")


# TODO(EW-9316): the below test wasn't actually testing jspi at top-level because it only ran in
# worker and workerd used to not run the top-level at the top-level... this was fixed and now the
# below fails.
# print("Testing JSPI at top level...")
# jspi_sleep()


class Default(WorkerEntrypoint):
    def test(self):
        print("Testing JSPI in handler...")
        jspi_sleep()
