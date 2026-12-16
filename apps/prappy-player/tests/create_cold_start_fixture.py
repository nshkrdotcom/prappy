"""Create an isolated real sampling server with a test-only HTTP response gate.

Run under scraper's pinned WSL environment, with PYTHONPATH pointing to its src:
  python create_cold_start_fixture.py --port 18782 --manifest /mnt/c/.../fixture.json

The returned manifest records this fixture's PID. Never stop the production server
or WSL to simulate a cold service. Authenticated POST gate_url + /hold, /release,
or /cancel control only this fixture; GET /state observes the barrier. Cancel
returns HTTP 503 to requests already held, while release lets them complete.
"""

import argparse
import asyncio
import hmac
import json
import os
from pathlib import Path
import secrets
import signal
import socket
import subprocess
import sys
import tempfile
import threading
import time
from urllib.error import URLError
from urllib.request import Request, urlopen


def windows_path(path):
    path = Path(path).resolve()
    parts = path.parts
    if len(parts) >= 3 and parts[1] == 'mnt' and len(parts[2]) == 1:
        return parts[2].upper() + ':\\' + '\\'.join(parts[3:])
    return '\\\\wsl.localhost\\' + os.environ['WSL_DISTRO_NAME'] + str(path).replace('/', '\\')


def request_json(url, token, *, method='GET', timeout=2):
    request = Request(url, method=method, headers={'Authorization': 'Bearer ' + token})
    with urlopen(request, timeout=timeout) as response:
        return json.load(response)


def gated_app(config):
    from fastapi import Depends, Header, HTTPException
    from fastapi.responses import JSONResponse
    from audioharvest.indexed_server import create_app
    from audioharvest.native_sources import NativeCatalog
    from audioharvest.services.native_saves import NativeRegionSaves

    token = Path(config['token_file']).read_text().strip()
    sources=NativeCatalog([Path(config['library'])],analysis_root=Path(config['directory'])/'analysis')
    sources.analysis.start()
    app=create_app(sources,token,saves=NativeRegionSaves(sources),source_roots=[Path(config['directory'])/'media'])
    gate = asyncio.Event()
    gate.set()
    held_requests = waiting_requests = cancelled_requests = cancellation_epoch = 0
    analysis_pending = 0
    catalog_offline = 0
    lose_save_reply = False

    def state():
        return {'ready': True, 'pid': os.getpid(), 'library_id': config['library_id'],
                'holding': not gate.is_set(), 'held_requests': held_requests,
                'waiting_requests': waiting_requests, 'cancelled_requests': cancelled_requests}

    def authenticate(authorization: str = Header(default='')):
        if not hmac.compare_digest(authorization, 'Bearer ' + token):
            raise HTTPException(401, 'invalid fixture credentials')

    @app.middleware('http')
    async def hold_product_requests(request, call_next):
        nonlocal held_requests, waiting_requests, cancelled_requests,catalog_offline,analysis_pending,lose_save_reply
        if request.url.path.startswith('/v1/') and not gate.is_set():
            if not hmac.compare_digest(request.headers.get('Authorization', ''), 'Bearer ' + token):
                return JSONResponse({'error': 'invalid credentials'}, status_code=401)
            epoch = cancellation_epoch
            held_requests += 1
            waiting_requests += 1
            try:
                await gate.wait()
            finally:
                waiting_requests -= 1
            if epoch != cancellation_epoch:
                cancelled_requests += 1
                return JSONResponse({'error': {'code': 'fixture_cancelled',
                                              'message': 'Held fixture request cancelled'}}, status_code=503)
        route = request.url.path
        response=await call_next(request)
        if response.status_code==200 and route.endswith('/native-saves') and lose_save_reply:
            lose_save_reply=False
            return JSONResponse({'error':{'code':'fixture_reply_lost','message':'Injected committed-save response loss'}},status_code=503)
        if response.status_code==200 and ((route.endswith('/audio') and analysis_pending) or (route in {'/v1/catalog','/v1/browse-catalog'} and catalog_offline)):
            if route.endswith('/audio'):analysis_pending-=1
            else:catalog_offline-=1
            body=json.loads(b''.join([chunk async for chunk in response.body_iterator]))
            if route.endswith('/audio'):
                body['analysis_state']='Queued';body.pop('waveform',None)
            else:
                for item in body['items']:item['state']='Offline'
            if route=='/v1/browse-catalog':
                import hashlib
                modified=JSONResponse(body)
                modified.headers['etag']='"'+hashlib.sha256(modified.body).hexdigest()+'"'
                return modified
            return JSONResponse(body)
        return response

    @app.post('/_fixture/lose-save-reply', dependencies=[Depends(authenticate)])
    async def lose_next_save_reply():
        nonlocal lose_save_reply
        lose_save_reply=True
        return {'armed':True}

    @app.post('/_fixture/append-source', dependencies=[Depends(authenticate)])
    def append_source():
        # Generated media only; exercise a real catalog change while UI filters stay active.
        import numpy as np
        import soundfile as sf
        from audioharvest.services.sources import SourceService
        name='appended-'+secrets.token_hex(8)
        path=Path(config['directory'])/'media'/(name+'.wav')
        sf.write(path,np.random.default_rng().uniform(-.1,.1,(96000,2)),32000,subtype='PCM_16')
        imported=SourceService(Path(config['library'])).import_file(path,complete=True,title='Appended recording '+name)
        return {'capture_id':imported['capture_id'],'sources':len(sources.snapshot()['items'])}

    @app.post('/_fixture/catalog-offline', dependencies=[Depends(authenticate)])
    async def inject_catalog_offline():
        nonlocal catalog_offline
        catalog_offline=1
        return {'catalog_offline':catalog_offline}

    @app.post('/_fixture/analysis-pending', dependencies=[Depends(authenticate)])
    async def inject_analysis_pending(count:int=2):
        nonlocal analysis_pending
        if not 0<=count<=10:raise HTTPException(400,'invalid fixture count')
        analysis_pending=count
        return {'analysis_pending':count}

    @app.get('/_fixture/state', dependencies=[Depends(authenticate)])
    async def inspect_gate():
        return state()

    @app.post('/_fixture/evict', dependencies=[Depends(authenticate)])
    def evict_source_pages(capture:str):
        # Only this fixture's imported encoded copy; no global cache drop.
        with sources.original(config['library_id'],capture).open('rb') as handle:
            os.posix_fadvise(handle.fileno(),0,0,os.POSIX_FADV_DONTNEED)
        return {'capture':capture,'advisory':'POSIX_FADV_DONTNEED'}

    @app.post('/_fixture/hold', dependencies=[Depends(authenticate)])
    async def hold_gate():
        gate.clear()
        return state()

    @app.post('/_fixture/release', dependencies=[Depends(authenticate)])
    async def release_gate():
        gate.set()
        return state()

    @app.post('/_fixture/cancel', dependencies=[Depends(authenticate)])
    async def cancel_gate():
        nonlocal cancellation_epoch
        cancellation_epoch += 1
        gate.set()
        return state()

    return app


def serve(state_path):
    import uvicorn
    config = json.loads(state_path.read_text())
    uvicorn.run(gated_app(config), host='127.0.0.1', port=config['port'],
                log_level='warning', access_log=False)


def create(port, manifest, directory, rate=48000, channels=2, subtype='PCM_16', source=None,codec='pcm',layout=None):
    import numpy as np
    import soundfile as sf
    from audioharvest.catalog.commits import Catalog
    from audioharvest.catalog.config import init_library
    from audioharvest.services.sources import SourceService
    from audioharvest.toolchain import binary

    if source and (codec!='pcm' or layout):raise ValueError('choose an untouched source original or generated codec/layout fixture')
    if port == 8765 or not 1024 <= port <= 65535:
        raise ValueError('choose a disposable port from 1024 through 65535, excluding production port 8765')
    if manifest.exists():
        raise FileExistsError(f'manifest already exists: {manifest}')
    with socket.socket() as probe:
        probe.bind(('127.0.0.1', port))
    if directory is None:
        directory = Path(tempfile.mkdtemp(prefix='prappy-cold-start-'))
    else:
        directory.mkdir(parents=True, exist_ok=False)
    directory = directory.resolve()
    media = directory / 'media'
    media.mkdir()
    if not 8000 <= rate <= 192000 or not 1 <= channels <= 32:
        raise ValueError('invalid fixture timeline')
    frames = np.arange(rate * 15, dtype=np.float64)
    generated={}
    for name, hz in [('previous', 440), ('mark', 660)]:
        # The standard editor regression navigates from the loud opening to a
        # quieter final passage to verify viewport-dependent amplitude fitting.
        amplitude = np.where(frames < 9 * rate, .2, .02)
        tone = amplitude * np.sin(frames * (2 * np.pi * hz / rate))
        sf.write(media / (name + '.wav'), np.repeat(tone[:, None], channels, axis=1), rate, subtype=subtype)
        generated[name]=media/(name+'.wav')
        if layout:
            mapped=media/(name+'-mapped.wav')
            subprocess.run([binary('ffmpeg'),'-v','error','-i',str(generated[name]),'-c:a','copy',
                            '-ch_layout',layout,str(mapped)],check=True)
            generated[name]=mapped
    library = directory / 'library'
    init_library(library, registry=directory / 'registry.json')
    service = SourceService(library)
    previous = service.import_file(generated['previous'], complete=True, title='Previous 440 Hz')
    marked_path=source or generated['mark']
    if codec!='pcm':
        marked_path=media/('mark.mka' if codec=='opus' else 'mark.m4a')
        subprocess.run([binary('ffmpeg'),'-v','error','-i',str(generated['mark']),'-c:a',
                        'libopus' if codec=='opus' else 'aac',str(marked_path)],check=True)
    marked = service.import_file(marked_path, complete=True,
                                 title='Marked recording' if source else 'Marked 660 Hz')
    library_id = Catalog(library).config.id
    token = secrets.token_urlsafe(48)
    token_file = directory / 'server.token'
    with os.fdopen(os.open(token_file, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600), 'w') as stream:
        stream.write(token + '\n')
    config = {'directory': str(directory), 'library': str(library), 'library_id': library_id,
              'token_file': str(token_file), 'port': port}
    state_path = directory / 'fixture-server.json'
    state_path.write_text(json.dumps(config, indent=2) + '\n')
    url = f'http://127.0.0.1:{port}'
    log = directory / 'server.log'
    with log.open('ab') as output:
        child = subprocess.Popen([sys.executable, str(Path(__file__).resolve()),
                                  '--serve-state', str(state_path)],
                                 stdin=subprocess.DEVNULL, stdout=output, stderr=output,
                                 start_new_session=True)
    (directory / 'server.pid').write_text(str(child.pid) + '\n')
    try:
        deadline = time.monotonic() + 30
        retry = threading.Event()
        while True:
            if child.poll() is not None:
                raise RuntimeError(f'fixture server exited; inspect {log}')
            try:
                ready = request_json(url + '/_fixture/state', token, timeout=.5)
                if ready['ready'] and ready['pid'] == child.pid:
                    break
            except (URLError, TimeoutError, ConnectionError):
                pass
            if time.monotonic() >= deadline:
                raise TimeoutError(f'fixture server did not become ready; inspect {log}')
            retry.wait(.05)
        previous_capture = request_json(url + '/v1/libraries/' + library_id + '/captures/' + previous['capture_id'] + '/audio', token)['capture']
        marked_capture = request_json(url + '/v1/libraries/' + library_id + '/captures/' + marked['capture_id'] + '/audio', token)['capture']
        result = {'url': url, 'token_file': windows_path(token_file), 'library_id': library_id,
                  'previous_capture': previous_capture,
                  'capture_id': marked['capture_id'], 'expected_sources':2, 'mark_capture':marked_capture,
                  'tone_hz': None if source else 660, 'gate_url': url + '/_fixture',
                  'fixture_pid': child.pid, 'fixture_start_ticks':Path(f'/proc/{child.pid}/stat').read_text().split()[21],
                  'generated_codec':None if source else codec,'channel_layout':layout,'fixture_directory': windows_path(directory),
                  'fixture_log': windows_path(log)}
        manifest.parent.mkdir(parents=True, exist_ok=True)
        with manifest.open('x') as stream:
            stream.write(json.dumps(result, indent=2) + '\n')
        print(json.dumps({'manifest': windows_path(manifest), 'url': url,
                          'pid': child.pid, 'gate_url': result['gate_url']}))
    except BaseException:
        try:
            os.killpg(child.pid, signal.SIGTERM)
        except ProcessLookupError:
            pass
        child.wait(timeout=10)
        raise


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--port', type=int)
    parser.add_argument('--manifest', type=Path)
    parser.add_argument('--directory', type=Path, help='new disposable Linux directory; defaults to /tmp')
    parser.add_argument('--rate', type=int, default=48000)
    parser.add_argument('--channels', type=int, default=2)
    parser.add_argument('--subtype', choices=['PCM_16','PCM_32','FLOAT','DOUBLE'], default='PCM_16')
    parser.add_argument('--layout',help='explicit speaker layout for generated WAV headers; never inferred for originals')
    parser.add_argument('--codec',choices=['pcm','opus','aac'],default='pcm',help='generated marked-source format')
    parser.add_argument('--source', type=Path, help='read-only original to import into this isolated fixture')
    parser.add_argument('--serve-state', type=Path, help=argparse.SUPPRESS)
    args = parser.parse_args()
    if args.serve_state:
        serve(args.serve_state)
    else:
        if args.port is None or args.manifest is None:
            parser.error('--port and --manifest are required')
        create(args.port, args.manifest.resolve(), args.directory, args.rate, args.channels, args.subtype,args.source,args.codec,args.layout)


if __name__ == '__main__':
    main()
