// SPDX-License-Identifier: LicenseRef-OIHS-1.2
// Copyright (C) 2026 HiBer2007
//
// Dependency-free RFC 6455 server side for the management panel's live
// screenshot stream. One binary message is one PNG frame. The capture callback
// is supplied by the Host plugin (it runs the kernel's screen capture command),
// so this module contains no VM logic and no authentication decision.

import crypto from 'node:crypto'

const WS_GUID = '258EAFA5-E914-47DA-95CA-C5AB0DC85B11'

function encodeFrame(opcode, payload) {
  const data = Buffer.isBuffer(payload) ? payload : Buffer.from(payload)
  const length = data.length
  let header
  if (length < 126) {
    header = Buffer.from([0x80 | opcode, length])
  } else if (length < 65536) {
    header = Buffer.alloc(4)
    header[0] = 0x80 | opcode
    header[1] = 126
    header.writeUInt16BE(length, 2)
  } else {
    header = Buffer.alloc(10)
    header[0] = 0x80 | opcode
    header[1] = 127
    header.writeBigUInt64BE(BigInt(length), 2)
  }
  return Buffer.concat([header, data])
}

function safeError(error) {
  if (error !== null && typeof error === 'object') {
    if (error.payload !== null && typeof error.payload === 'object') return error.payload
    if (typeof error.code === 'string' || typeof error.message === 'string') {
      return { code: error.code ?? 'STREAM_FAILED', message: String(error.message ?? error) }
    }
  }
  return { code: 'STREAM_FAILED', message: String(error) }
}

/**
 * Completes the WebSocket handshake and starts pushing captured PNG frames.
 *
 * @param {object} options
 * @param {import('node:http').IncomingMessage} options.req
 * @param {import('node:stream').Duplex} options.socket
 * @param {Buffer=} options.head Bytes already read after the upgrade headers.
 * @param {() => Promise<{bytes: Buffer|Uint8Array, width?: number, height?: number}>} options.capture
 * @param {number=} options.intervalMs Delay between completed captures.
 * @returns {{close: () => void, frames: () => number}}
 */
export function startScreenshotStream({
  req,
  socket,
  head,
  capture,
  intervalMs = 700,
} = {}) {
  const key = req?.headers?.['sec-websocket-key']
  const upgrade = String(req?.headers?.upgrade ?? '').toLowerCase()
  if (typeof key !== 'string' || key === '' || upgrade !== 'websocket') {
    socket.write('HTTP/1.1 400 Bad Request\r\nConnection: close\r\n\r\n')
    socket.destroy()
    return { close() {}, frames() { return 0 } }
  }

  const accept = crypto.createHash('sha1').update(`${key}${WS_GUID}`).digest('base64')
  socket.write(
    'HTTP/1.1 101 Switching Protocols\r\n'
    + 'Upgrade: websocket\r\n'
    + 'Connection: Upgrade\r\n'
    + `Sec-WebSocket-Accept: ${accept}\r\n`
    + 'Cache-Control: no-store\r\n\r\n',
  )

  let closed = false
  let timer
  let frameCount = 0
  let rx = Buffer.alloc(0)
  let fragments = []
  let fragmentOpcode = 0

  const stop = () => {
    if (closed) return
    closed = true
    clearTimeout(timer)
  }
  const closeSocket = () => {
    stop()
    try {
      socket.end()
    } catch {
      socket.destroy()
    }
  }
  const send = (opcode, payload) => {
    if (closed || socket.destroyed) return false
    try {
      return socket.write(encodeFrame(opcode, payload))
    } catch {
      stop()
      return false
    }
  }
  const sendText = value => send(0x1, Buffer.from(JSON.stringify(value), 'utf8'))

  const handleMessage = (opcode, payload) => {
    if (opcode === 0x9) {
      send(0xa, payload)
      return
    }
    if (opcode === 0x8) {
      send(0x8, Buffer.alloc(0))
      closeSocket()
    }
  }

  const parse = () => {
    while (!closed) {
      if (rx.length < 2) return
      const first = rx[0]
      const second = rx[1]
      const fin = (first & 0x80) !== 0
      const opcode = first & 0x0f
      const masked = (second & 0x80) !== 0
      let length = second & 0x7f
      let offset = 2
      if (length === 126) {
        if (rx.length < 4) return
        length = rx.readUInt16BE(2)
        offset = 4
      } else if (length === 127) {
        if (rx.length < 10) return
        length = Number(rx.readBigUInt64BE(2))
        offset = 10
      }
      if (!Number.isSafeInteger(length) || length < 0 || length > 1_048_576) {
        closeSocket()
        return
      }
      let mask
      if (masked) {
        if (rx.length < offset + 4) return
        mask = rx.subarray(offset, offset + 4)
        offset += 4
      }
      if (rx.length < offset + length) return
      const payload = Buffer.from(rx.subarray(offset, offset + length))
      rx = rx.subarray(offset + length)
      if (masked) {
        for (let index = 0; index < payload.length; index += 1) {
          payload[index] ^= mask[index % 4]
        }
      }
      if (opcode === 0x8 || opcode === 0x9) {
        handleMessage(opcode, payload)
        if (closed) return
        continue
      }
      if (opcode === 0x2 || opcode === 0x0) {
        fragments.push(payload)
        if (opcode !== 0x0) fragmentOpcode = opcode
        if (fin) {
          fragments = []
          fragmentOpcode = 0
        }
        continue
      }
      if (opcode === 0x1) {
        // Text messages are reserved for future client commands; ignore them.
      }
      if (!fin && opcode !== 0x0) fragmentOpcode = opcode
      if (fin) fragmentOpcode = 0
    }
  }

  socket.on('data', chunk => {
    rx = Buffer.concat([rx, chunk])
    parse()
  })
  socket.on('error', () => stop())
  socket.on('close', () => stop())
  if (Buffer.isBuffer(head) && head.length > 0) {
    rx = Buffer.concat([rx, head])
    parse()
  }

  if (!socket.destroyed) sendText({ ok: true, type: 'ready' })

  const pump = async () => {
    if (closed) return
    try {
      const frame = await capture()
      if (closed) return
      const bytes = frame?.bytes
      if (!bytes || bytes.length === 0) throw new Error('capture returned no image bytes')
      const wrote = send(0x2, bytes)
      if (wrote === false && closed) return
      frameCount += 1
      if (typeof frame.width === 'number' && typeof frame.height === 'number' && frameCount === 1) {
        sendText({ ok: true, type: 'meta', width: frame.width, height: frame.height })
      }
      if (socket.writableNeedDrain && !socket.destroyed) {
        await new Promise(resolve => {
          const done = () => {
            socket.off('drain', done)
            socket.off('close', done)
            resolve()
          }
          socket.once('drain', done)
          socket.once('close', done)
        })
      }
    } catch (error) {
      if (!closed) {
        sendText({ ok: false, error: safeError(error) })
        closeSocket()
      }
      return
    }
    if (!closed) timer = setTimeout(() => { void pump() }, Math.max(0, intervalMs))
  }
  void pump()

  return {
    close: closeSocket,
    frames: () => frameCount,
    // The Host uses this channel for small JSON control messages (for example
    // the virtual-pointer feedback for a VM). Returns false after close.
    send: value => sendText(value),
  }
}

export const __internals = { encodeFrame }
