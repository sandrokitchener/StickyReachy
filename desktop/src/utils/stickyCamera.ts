import { STICKY_URL } from '../config/stickyPort';

export type PreviewState = 'off' | 'connecting' | 'live' | 'failed';

export function streamStickyCamera(
  canvas: HTMLCanvasElement,
  setState: (state: PreviewState) => void
) {
  const context = canvas.getContext('2d');
  let socket: WebSocket;
  try {
    socket = new WebSocket(STICKY_URL.replace(/^http/, 'ws') + '/api/sticky/camera');
  } catch {
    setState('failed');
    return;
  }
  let closed = false;
  let live = false;
  // The first preview may install the separate camera runtime.
  let timer = setTimeout(fail, 75000);

  function stop() {
    if (closed) return;
    closed = true;
    clearTimeout(timer);
    socket.onmessage = socket.onclose = null;
    socket.close();
  }

  function fail() {
    if (closed) return;
    stop();
    setState('failed');
  }

  socket.onclose = event => {
    stop();
    setState(event.code === 1000 ? 'off' : 'failed');
  };

  socket.onmessage = async ({ data }) => {
    if (!context || !(data instanceof Blob)) return fail();
    let frame: ImageBitmap | undefined;
    try {
      frame = await createImageBitmap(data.slice(0, data.size, 'image/jpeg'));
      if (closed || socket.readyState !== WebSocket.OPEN) return;
      if (canvas.width !== frame.width) canvas.width = frame.width;
      if (canvas.height !== frame.height) canvas.height = frame.height;
      context.drawImage(frame, 0, 0);
      if (!live) {
        live = true;
        setState('live');
      }
      // Never leave a frozen frame labelled live, or queue video behind a slow decoder.
      clearTimeout(timer);
      timer = setTimeout(fail, 4000);
      socket.send('next');
    } catch {
      fail();
    } finally {
      frame?.close();
    }
  };
  return stop;
}
