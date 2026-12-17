// SPDX-License-Identifier: LicenseRef-OIHS-1.2
// Copyright (C) 2026 HiBer2007
import { test } from 'node:test'
import assert from 'node:assert/strict'
import http from 'node:http'
import { startScreenshotStream } from '../screenshot-stream.js'

test('screenshot stream: handshake then binary frames over a real socket', async () => {
  const frame = Buffer.from([0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a, 1, 2, 3])
  let captures = 0
  const server = http.createServer((_request, response) => {
    response.statusCode = 404
    response.end()
  })
  server.on('upgrade', (request, socket, head) => {
    startScreenshotStream({
      req: request,
      socket,
      head,
      capture: async () => {
        captures += 1
        return { bytes: frame, width: 1, height: 1 }
      },
      intervalMs: 10,
    })
  })
  await new Promise(resolve => server.listen(0, '127.0.0.1', resolve))
  const { port } = server.address()
  try {
    const client = new WebSocket(`ws://127.0.0.1:${port}/stream`)
    client.binaryType = 'arraybuffer'
    const seen = []
    const result = await new Promise((resolve, reject) => {
      const timer = setTimeout(() => reject(new Error('stream did not deliver frames')), 5000)
      client.onmessage = event => {
        if (typeof event.data === 'string') {
          const message = JSON.parse(event.data)
          if (message.type === 'ready') seen.push('ready')
          return
        }
        seen.push(Buffer.from(event.data))
        if (seen.filter(item => Buffer.isBuffer(item)).length >= 2) {
          clearTimeout(timer)
          resolve(true)
        }
      }
      client.onerror = event => {
        clearTimeout(timer)
        reject(new Error(String(event.message ?? 'websocket error')))
      }
    })
    assert.equal(result, true)
    const frames = seen.filter(item => Buffer.isBuffer(item))
    assert.ok(frames.length >= 2)
    assert.deepEqual(frames[0], frame)
    assert.ok(seen.includes('ready'))
    assert.ok(captures >= 2)
    client.close()
  } finally {
    await new Promise(resolve => server.close(resolve))
  }
})

test('screenshot stream: capture errors become an error text frame', async () => {
  const server = http.createServer((_request, response) => response.end())
  server.on('upgrade', (request, socket, head) => {
    startScreenshotStream({
      req: request,
      socket,
      head,
      capture: async () => { throw Object.assign(new Error('nope'), { code: 'CAPTURE_FAILED' }) },
      intervalMs: 10,
    })
  })
  await new Promise(resolve => server.listen(0, '127.0.0.1', resolve))
  const { port } = server.address()
  try {
    const client = new WebSocket(`ws://127.0.0.1:${port}/stream`)
    const error = await new Promise((resolve, reject) => {
      const timer = setTimeout(() => reject(new Error('no error frame')), 5000)
      client.onmessage = event => {
        if (typeof event.data !== 'string') return
        const message = JSON.parse(event.data)
        if (message.ok === false) {
          clearTimeout(timer)
          resolve(message.error)
        }
      }
      client.onerror = () => {}
    })
    assert.equal(error.code, 'CAPTURE_FAILED')
    assert.equal(error.message, 'nope')
  } finally {
    await new Promise(resolve => server.close(resolve))
  }
})

test('screenshot stream: the handle sends pointer control messages', async () => {
  let handle
  const server = http.createServer((_request, response) => response.end())
  server.on('upgrade', (request, socket, head) => {
    handle = startScreenshotStream({
      req: request,
      socket,
      head,
      capture: () => new Promise(() => {}),
      intervalMs: 10,
    })
  })
  await new Promise(resolve => server.listen(0, '127.0.0.1', resolve))
  const { port } = server.address()
  try {
    const client = new WebSocket(`ws://127.0.0.1:${port}/stream`)
    const pointer = await new Promise((resolve, reject) => {
      const timer = setTimeout(() => reject(new Error('no pointer control message')), 5000)
      client.onmessage = event => {
        if (typeof event.data !== 'string') return
        const message = JSON.parse(event.data)
        if (message.type === 'ready') {
          handle.send({ ok: true, type: 'pointer', vm: 'vm-1', pointer: null })
        } else if (message.type === 'pointer') {
          clearTimeout(timer)
          resolve(message)
        }
      }
      client.onerror = () => {}
    })
    assert.deepEqual(pointer, { ok: true, type: 'pointer', vm: 'vm-1', pointer: null })
    client.close()
  } finally {
    handle?.close()
    await new Promise(resolve => server.close(resolve))
  }
})
