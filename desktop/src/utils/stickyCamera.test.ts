import { afterEach, describe, expect, it, vi } from 'vitest';
import { streamStickyCamera } from './stickyCamera';

function preview() {
  vi.useFakeTimers();
  const send = vi.fn();
  const close = vi.fn();
  const state = vi.fn();
  const drawImage = vi.fn();
  const canvas = { getContext: () => ({ drawImage }) } as unknown as HTMLCanvasElement;
  const frame = { width: 160, height: 120, close: vi.fn() };
  const decode = vi.fn().mockResolvedValue(frame);
  let socket!: WebSocket;
  vi.stubGlobal('createImageBitmap', decode);
  vi.stubGlobal(
    'WebSocket',
    class {
      static OPEN = 1;
      readyState = 1;
      send = send;
      close = close;
      constructor(readonly url: string) {
        socket = this as unknown as WebSocket;
      }
    }
  );
  const stop = streamStickyCamera(canvas, state);
  const receive = () =>
    socket.onmessage!(new MessageEvent('message', { data: new Blob(['jpeg']) }));
  return { socket, receive, stop, send, close, state, frame, drawImage, decode };
}

describe('Sticky camera preview', () => {
  afterEach(() => {
    vi.unstubAllGlobals();
    vi.useRealTimers();
  });

  it('requests one new JPEG after drawing each frame and clears a stalled feed', async () => {
    const { socket, receive, send, close, state, frame, drawImage } = preview();
    expect(socket.url).toBe('ws://localhost:18001/api/sticky/camera');
    vi.advanceTimersByTime(60000); // Allow for setup on first use.
    expect(close).not.toHaveBeenCalled();
    const first = receive();
    expect(send).not.toHaveBeenCalled();
    await first;
    expect(drawImage).toHaveBeenCalledWith(frame, 0, 0);
    expect(state).toHaveBeenLastCalledWith('live');
    vi.advanceTimersByTime(3000);
    await receive();
    vi.advanceTimersByTime(3000);
    expect(send.mock.calls).toEqual([['next'], ['next']]);
    expect(frame.close).toHaveBeenCalledTimes(2);
    expect(close).not.toHaveBeenCalled();
    vi.advanceTimersByTime(1000);
    expect(close).toHaveBeenCalledOnce();
    expect(state).toHaveBeenLastCalledWith('failed');
  });

  it('stops while decoding without leaking the frame or starting another request', async () => {
    const { receive, stop, send, close, state, frame, drawImage } = preview();
    const incoming = receive();
    stop!();
    await incoming;
    vi.runAllTimers();
    expect(close).toHaveBeenCalledOnce();
    expect(frame.close).toHaveBeenCalledOnce();
    expect(drawImage).not.toHaveBeenCalled();
    expect(send).not.toHaveBeenCalled();
    expect(state).not.toHaveBeenCalled();
  });

  it('closes a malformed stream without acknowledging it', async () => {
    const { receive, send, close, state, decode } = preview();
    decode.mockRejectedValueOnce(new Error('Invalid JPEG'));
    await receive();
    expect(close).toHaveBeenCalledOnce();
    expect(send).not.toHaveBeenCalled();
    expect(state).toHaveBeenCalledWith('failed');
  });
});
