// SPDX-License-Identifier: LicenseRef-OIHS-1.1
// Copyright (C) 2026 HiBer2007
//
// Minimal Proxmox VE API + VNC-over-WebSocket test double. It is intentionally
// dependency-free: the RFB server, WebSocket framing and form parsing are all
// implemented here so the PVE backend can be exercised without a cluster.

import http from 'node:http'
import crypto from 'node:crypto'

const port = Number(process.argv[2] ?? 18006)
const expectedToken = 'PVEAPIToken=root@pam!test=secret'
const state = {
  nextid: 100,
  vms: new Map([['9000', {
    vmid: '9000',
    name: 'pve-template',
    memory: 1024,
    cores: 1,
    status: 'stopped',
    qmpstatus: 'stopped',
    scsi0: 'local-lvm:base-9000-disk-0',
    net0: 'virtio=BC:24:11:00:00:01,bridge=vmbr0',
    ide2: '',
    ostype: 'l26',
    template: 1,
    snapshots: [],
  }]]),
  deleted: [],
  requests: [],
  imports: new Map(),
  importHistory: [],
}

function sendJson(res, status, payload) {
  const body = JSON.stringify(payload)
  res.writeHead(status, {
    'content-type': 'application/json',
    'content-length': Buffer.byteLength(body),
  })
  res.end(body)
}

function readBody(req) {
  return new Promise(resolve => {
    const chunks = []
    req.on('data', chunk => chunks.push(chunk))
    req.on('end', () => resolve(Buffer.concat(chunks)))
  })
}

function parseMultipart(body, contentType) {
  const header = /boundary=(?:"([^"]+)"|([^;]+))/i.exec(contentType ?? '')
  if (!header) return []
  const boundary = Buffer.from('--' + (header[1] ?? header[2]).trim())
  const parts = []
  let position = body.indexOf(boundary)
  while (position >= 0) {
    position += boundary.length
    if (body.subarray(position, position + 2).toString('utf8') === '--') break
    if (body.subarray(position, position + 2).toString('utf8') === '\r\n') position += 2
    const headerEnd = body.indexOf('\r\n\r\n', position)
    if (headerEnd < 0) break
    const next = body.indexOf(boundary, headerEnd + 4)
    if (next < 0) break
    let end = next
    if (end >= 2 && body[end - 2] === 13 && body[end - 1] === 10) end -= 2
    const headers = body.subarray(position, headerEnd).toString('utf8')
    const name = /name="([^"]+)"/.exec(headers)?.[1] ?? ''
    const filename = /filename="([^"]*)"/.exec(headers)?.[1] ?? null
    parts.push({ name, filename, data: body.subarray(headerEnd + 4, end) })
    position = next
  }
  return parts
}

function upid(node, vmid, op) {
  return `UPID:${node}:00000001:00000001:00000001:${op}:${vmid}:root@pam:`
}

function current(vm) {
  return {
    status: vm.status,
    qmpstatus: vm.qmpstatus,
    vmid: Number(vm.vmid),
    name: vm.name,
    memory: Number(vm.memory ?? 0),
    cores: Number(vm.cores ?? 0),
    scsi0: vm.scsi0 ?? '',
    net0: vm.net0 ?? '',
    ide2: vm.ide2 ?? '',
  }
}

function handleApi(req, res, url, body) {
  if (url.pathname === '/__state') {
    sendJson(res, 200, {
      nextid: state.nextid,
      vms: [...state.vms.values()],
      deleted: state.deleted,
      requests: state.requests,
      imports: [...state.imports.values()],
      importHistory: state.importHistory,
    })
    return
  }
  if (req.headers.authorization !== expectedToken) {
    sendJson(res, 401, { data: null, errors: { auth: 'bad token' } })
    return
  }
  const path = url.pathname.replace(/^\/api2\/json/, '')
  let match
  if (req.method === 'POST' &&
      (match = path.match(/^\/nodes\/([^/]+)\/storage\/([^/]+)\/upload$/))) {
    const bodyBuffer = Buffer.isBuffer(body) ? body : Buffer.from(String(body))
    const parts = parseMultipart(bodyBuffer, req.headers['content-type'])
    const content = parts.find(part => part.name === 'content' && part.filename === null)
    const file = parts.find(part => part.name === 'filename' && part.filename !== null)
    state.requests.push({ method: 'POST', path,
      body: `<multipart ${bodyBuffer.length} bytes filename=${file?.filename ?? ''}>` })
    if (!content || !file || content.data.toString('utf8') !== 'import') {
      sendJson(res, 400, { data: null, errors: { filename: 'expected content=import and filename file part' } })
      return
    }
    const filename = file.filename.replace(/[^A-Za-z0-9._-]/g, '_')
    const volid = `${match[2]}:import/${filename}`
    const imported = {
      volid,
      size: file.data.length,
      sha256: crypto.createHash('sha256').update(file.data).digest('hex'),
    }
    state.imports.set(volid, imported)
    state.importHistory.push(imported)
    sendJson(res, 200, { data: upid(match[1], '0', 'imgcopy') })
    return
  }
  const form = new URLSearchParams(Buffer.isBuffer(body) ? body.toString('utf8') : body)
  state.requests.push({ method: req.method, path,
    body: Buffer.isBuffer(body) ? body.toString('utf8') : body })

  if (req.method === 'GET' && path === '/nodes') {
    sendJson(res, 200, { data: [{ node: 'pve1', status: 'online' }] })
    return
  }
  if (req.method === 'GET' && path === '/cluster/nextid') {
    sendJson(res, 200, { data: String(state.nextid) })
    return
  }
  if ((match = path.match(/^\/nodes\/([^/]+)\/storage\/([^/]+)\/content$/)) &&
      req.method === 'GET') {
    const filter = url.searchParams.get('content')
    const entries = [...state.imports.entries()]
      .filter(([volid]) => volid.startsWith(`${match[2]}:import/`))
      .filter(() => !filter || filter === 'import')
      .map(([volid, item]) => ({
        volid,
        content: 'import',
        format: volid.slice(volid.lastIndexOf('.') + 1),
        size: item.size,
      }))
    sendJson(res, 200, { data: entries })
    return
  }
  if ((match = path.match(/^\/nodes\/([^/]+)\/storage\/([^/]+)\/content\/(.+)$/)) &&
      req.method === 'DELETE') {
    const volid = decodeURIComponent(match[3])
    const existed = state.imports.delete(volid)
    sendJson(res, existed ? 200 : 404, { data: null })
    return
  }
  if ((match = path.match(/^\/nodes\/([^/]+)\/tasks\/(.+)\/status$/))) {
    sendJson(res, 200, {
      data: { status: 'stopped', exitstatus: 'OK', upid: decodeURIComponent(match[2]) },
    })
    return
  }
  if (req.method === 'POST' && /^\/nodes\/[^/]+\/qemu$/.test(path)) {
    const vmid = String(form.get('vmid') ?? '')
    if (!vmid) {
      sendJson(res, 400, { data: null, errors: { vmid: 'missing' } })
      return
    }
    state.nextid = Math.max(state.nextid, Number(vmid) + 1)
    state.vms.set(vmid, {
      vmid,
      name: form.get('name') ?? `vm-${vmid}`,
      memory: Number(form.get('memory') ?? 512),
      cores: Number(form.get('cores') ?? 1),
      status: 'stopped',
      qmpstatus: 'stopped',
      scsi0: form.get('scsi0') ?? '',
      net0: form.get('net0') ?? '',
      ide2: form.get('ide2') ?? '',
      ostype: form.get('ostype') ?? '',
      snapshots: [],
    })
    sendJson(res, 200, { data: upid('pve1', vmid, 'qmcreate') })
    return
  }
  if ((match = path.match(/^\/nodes\/([^/]+)\/qemu\/([^/]+)\/clone$/)) && req.method === 'POST') {
    const vmid = String(form.get('newid') ?? state.nextid)
    const source = state.vms.get(match[2])
    state.nextid = Math.max(state.nextid, Number(vmid) + 1)
    const clone = {
      ...(source ?? {
        memory: 512,
        cores: 1,
        scsi0: 'local-lvm:1',
        net0: '',
        ide2: '',
      }),
      vmid,
      name: form.get('name') ?? `clone-${vmid}`,
      status: 'stopped',
      qmpstatus: 'stopped',
      snapshots: [],
    }
    delete clone.template
    state.vms.set(vmid, clone)
    sendJson(res, 200, { data: upid(match[1], vmid, 'qmclone') })
    return
  }
  if ((match = path.match(/^\/nodes\/([^/]+)\/qemu\/([^/]+)$/)) && req.method === 'DELETE') {
    const vmid = match[2]
    state.vms.delete(vmid)
    state.deleted.push(vmid)
    sendJson(res, 200, { data: upid(match[1], vmid, 'qmdestroy') })
    return
  }
  if ((match = path.match(/^\/nodes\/([^/]+)\/qemu\/([^/]+)\/status\/current$/)) &&
      req.method === 'GET') {
    const vm = state.vms.get(match[2])
    if (!vm) {
      sendJson(res, 404, { data: null, errors: { vmid: 'not found' } })
      return
    }
    sendJson(res, 200, { data: current(vm) })
    return
  }
  if ((match = path.match(/^\/nodes\/([^/]+)\/qemu\/([^/]+)\/snapshot$/)) &&
      req.method === 'GET') {
    const vm = state.vms.get(match[2])
    if (!vm) {
      sendJson(res, 404, { data: null, errors: { vmid: 'not found' } })
      return
    }
    const list = [{
      name: 'current',
      description: 'You are here!',
      parent: vm.snapshots.length > 0 ? vm.snapshots[vm.snapshots.length - 1].name : null,
      running: vm.status === 'running' ? 1 : 0,
    }]
    for (const snapshot of vm.snapshots) {
      list.push({
        name: snapshot.name,
        description: snapshot.description,
        snaptime: snapshot.snaptime,
        vmstate: snapshot.vmstate ? 1 : 0,
        parent: snapshot.parent,
      })
    }
    sendJson(res, 200, { data: list })
    return
  }
  if ((match = path.match(/^\/nodes\/([^/]+)\/qemu\/([^/]+)\/snapshot$/)) &&
      req.method === 'POST') {
    const vm = state.vms.get(match[2])
    if (!vm) {
      sendJson(res, 404, { data: null, errors: { vmid: 'not found' } })
      return
    }
    const snapname = String(form.get('snapname') ?? '')
    if (!snapname || snapname === 'current') {
      sendJson(res, 400, { data: null, errors: { snapname: 'invalid snapshot name' } })
      return
    }
    if (vm.snapshots.some(snapshot => snapshot.name === snapname)) {
      sendJson(res, 400, { data: null, errors: { snapname: 'snapshot already exists' } })
      return
    }
    vm.snapshots.push({
      name: snapname,
      description: form.get('description') ?? '',
      snaptime: Math.floor(Date.now() / 1000),
      vmstate: form.get('vmstate') === '1' || form.get('vmstate') === 'true' ? 1 : 0,
      parent: vm.snapshots.length > 0 ? vm.snapshots[vm.snapshots.length - 1].name : null,
      status: vm.status,
      qmpstatus: vm.qmpstatus,
    })
    sendJson(res, 200, { data: upid(match[1], match[2], 'qmsnapshot') })
    return
  }
  if ((match = path.match(/^\/nodes\/([^/]+)\/qemu\/([^/]+)\/snapshot\/([^/]+)\/rollback$/)) &&
      req.method === 'POST') {
    const vm = state.vms.get(match[2])
    if (!vm) {
      sendJson(res, 404, { data: null, errors: { vmid: 'not found' } })
      return
    }
    const snapname = decodeURIComponent(match[3])
    const snapshot = vm.snapshots.find(entry => entry.name === snapname)
    if (!snapshot) {
      sendJson(res, 404, { data: null, errors: { snapname: 'snapshot not found' } })
      return
    }
    if (snapshot.vmstate) {
      vm.status = snapshot.status ?? 'running'
      vm.qmpstatus = snapshot.qmpstatus ?? 'running'
    } else {
      vm.status = 'stopped'
      vm.qmpstatus = 'stopped'
    }
    sendJson(res, 200, { data: upid(match[1], match[2], 'qmrollback') })
    return
  }
  if ((match = path.match(/^\/nodes\/([^/]+)\/qemu\/([^/]+)\/snapshot\/([^/]+)$/)) &&
      req.method === 'DELETE') {
    const vm = state.vms.get(match[2])
    if (!vm) {
      sendJson(res, 404, { data: null, errors: { vmid: 'not found' } })
      return
    }
    const snapname = decodeURIComponent(match[3])
    const index = vm.snapshots.findIndex(entry => entry.name === snapname)
    if (index < 0) {
      sendJson(res, 404, { data: null, errors: { snapname: 'snapshot not found' } })
      return
    }
    vm.snapshots.splice(index, 1)
    sendJson(res, 200, { data: upid(match[1], match[2], 'qmdelsnapshot') })
    return
  }
  if ((match = path.match(/^\/nodes\/([^/]+)\/qemu\/([^/]+)\/config$/)) && req.method === 'GET') {
    const vm = state.vms.get(match[2])
    if (!vm) {
      sendJson(res, 404, { data: null, errors: { vmid: 'not found' } })
      return
    }
    const config = {
      name: vm.name ?? '',
      memory: Number(vm.memory ?? 0),
      cores: Number(vm.cores ?? 0),
      scsi0: vm.scsi0 ?? '',
      net0: vm.net0 ?? '',
      ide2: vm.ide2 ?? '',
      ostype: vm.ostype ?? '',
    }
    if (vm.template) config.template = 1
    sendJson(res, 200, { data: config })
    return
  }
  if ((match = path.match(/^\/nodes\/([^/]+)\/qemu\/([^/]+)\/config$/)) && req.method === 'PUT') {
    const vm = state.vms.get(match[2])
    if (!vm) {
      sendJson(res, 404, { data: null, errors: { vmid: 'not found' } })
      return
    }
    if (form.has('name')) vm.name = form.get('name')
    if (form.has('memory')) vm.memory = Number(form.get('memory'))
    if (form.has('cores')) vm.cores = Number(form.get('cores'))
    if (form.has('net0')) vm.net0 = form.get('net0')
    sendJson(res, 200, { data: null })
    return
  }
  if ((match = path.match(/^\/nodes\/([^/]+)\/qemu\/([^/]+)\/resize$/)) && req.method === 'POST') {
    const vm = state.vms.get(match[2])
    if (!vm) {
      sendJson(res, 404, { data: null, errors: { vmid: 'not found' } })
      return
    }
    const size = String(form.get('size') ?? '')
    const gb = Number(size.replace(/G$/i, ''))
    if (Number.isFinite(gb)) vm.scsi0 = `local-lvm:${gb}`
    sendJson(res, 200, { data: upid(match[1], match[2], 'qmresize') })
    return
  }
  if ((match = path.match(/^\/nodes\/([^/]+)\/qemu\/([^/]+)\/vncproxy$/)) && req.method === 'POST') {
    const vm = state.vms.get(match[2])
    if (!vm) {
      sendJson(res, 404, { data: null, errors: { vmid: 'not found' } })
      return
    }
    sendJson(res, 200, {
      data: {
        user: 'root@pam',
        // Include characters that need URL-encoding in vncwebsocket URLs.
        ticket: `ticket-${match[2]}:root@pam`,
        port: 5900,
        // Real PVE only returns this with generate-password=1; return a fixed
        // value here so optional pass-through in connect info is exercised.
        password: 'vnc-fixed-password',
      },
    })
    return
  }
  if ((match = path.match(/^\/nodes\/([^/]+)\/qemu\/([^/]+)\/status\/(start|stop|shutdown|suspend|resume)$/)) &&
      req.method === 'POST') {
    const vm = state.vms.get(match[2])
    if (!vm) {
      sendJson(res, 404, { data: null, errors: { vmid: 'not found' } })
      return
    }
    if (match[3] === 'start' || match[3] === 'resume') {
      vm.status = 'running'
      vm.qmpstatus = 'running'
    } else if (match[3] === 'suspend') {
      vm.qmpstatus = 'paused'
    } else {
      vm.status = 'stopped'
      vm.qmpstatus = 'stopped'
    }
    sendJson(res, 200, { data: upid(match[1], match[2], `qm${match[3]}`) })
    return
  }

  sendJson(res, 404, { data: null, errors: { path: `unknown ${req.method} ${path}` } })
}

const server = http.createServer(async (req, res) => {
  const url = new URL(req.url, 'http://127.0.0.1')
  if (url.pathname === '/__state') {
    sendJson(res, 200, {
      nextid: state.nextid,
      vms: [...state.vms.values()],
      deleted: state.deleted,
      requests: state.requests,
      imports: [...state.imports.values()],
      importHistory: state.importHistory,
    })
    return
  }
  const body = await readBody(req)
  handleApi(req, res, url, body)
})

function wsFrame(opcode, payload) {
  const length = payload.length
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
  return Buffer.concat([header, payload])
}

function wsSend(socket, opcode, payload) {
  if (!socket.destroyed) socket.write(wsFrame(opcode, payload))
}

function startRfb(socket) {
  const width = 320
  const height = 240
  const pixelFormat = Buffer.from([32, 24, 0, 1, 0, 255, 0, 255, 0, 255, 16, 8, 0, 0, 0, 0])
  const name = Buffer.from('fake-pve-vnc')
  const serverInit = Buffer.alloc(4 + 16 + 4 + name.length)
  serverInit.writeUInt16BE(width, 0)
  serverInit.writeUInt16BE(height, 2)
  pixelFormat.copy(serverInit, 4)
  serverInit.writeUInt32BE(name.length, 20)
  name.copy(serverInit, 24)
  let buffer = Buffer.alloc(0)
  let state = 'version'

  const frame = Buffer.alloc(width * height * 4)
  for (let y = 0; y < height; y += 1) {
    for (let x = 0; x < width; x += 1) {
      const offset = (y * width + x) * 4
      frame[offset] = Math.floor((x * 255) / width)
      frame[offset + 1] = Math.floor((y * 255) / height)
      frame[offset + 2] = 0x40
      frame[offset + 3] = 0
    }
  }
  function onMessage(text) {
    buffer = Buffer.concat([buffer, text])
    for (;;) {
      if (state === 'version') {
        if (buffer.length < 12) return
        buffer = buffer.subarray(12)
        wsSend(socket, 2, Buffer.from([1, 1]))
        state = 'security'
      } else if (state === 'security') {
        if (buffer.length < 1) return
        buffer = buffer.subarray(1)
        wsSend(socket, 2, Buffer.from([0, 0, 0, 0]))
        state = 'clientinit'
      } else if (state === 'clientinit') {
        if (buffer.length < 1) return
        buffer = buffer.subarray(1)
        wsSend(socket, 2, serverInit)
        state = 'messages'
      } else {
        if (buffer.length < 1) return
        const type = buffer[0]
        if (type === 0) {
          if (buffer.length < 20) return
          buffer = buffer.subarray(20)
        } else if (type === 2) {
          if (buffer.length < 4) return
          const count = buffer.readUInt16BE(2)
          const total = 4 + count * 4
          if (buffer.length < total) return
          buffer = buffer.subarray(total)
        } else if (type === 3) {
          if (buffer.length < 10) return
          buffer = buffer.subarray(10)
          const header = Buffer.alloc(4)
          header.writeUInt16BE(1, 2)
          const rect = Buffer.alloc(12)
          rect.writeUInt16BE(0, 0)
          rect.writeUInt16BE(0, 2)
          rect.writeUInt16BE(width, 4)
          rect.writeUInt16BE(height, 6)
          rect.writeInt32BE(0, 8)
          wsSend(socket, 2, Buffer.concat([header, rect, frame]))
        } else if (type === 4) {
          if (buffer.length < 8) return
          buffer = buffer.subarray(8)
        } else if (type === 5) {
          if (buffer.length < 6) return
          buffer = buffer.subarray(6)
        } else if (type === 6) {
          if (buffer.length < 8) return
          const length = buffer.readUInt32BE(4)
          if (buffer.length < 8 + length) return
          buffer = buffer.subarray(8 + length)
        } else {
          socket.destroy()
          return
        }
      }
    }
  }
  wsSend(socket, 2, Buffer.from('RFB 003.008\n'))

  let wsBuffer = Buffer.alloc(0)
  let fragments = []
  socket.on('data', chunk => {
    wsBuffer = Buffer.concat([wsBuffer, chunk])
    for (;;) {
      if (wsBuffer.length < 2) return
      const first = wsBuffer[0]
      const second = wsBuffer[1]
      const fin = (first & 0x80) !== 0
      const opcode = first & 0x0f
      const masked = (second & 0x80) !== 0
      let length = second & 0x7f
      let offset = 2
      if (length === 126) {
        if (wsBuffer.length < 4) return
        length = wsBuffer.readUInt16BE(2)
        offset = 4
      } else if (length === 127) {
        if (wsBuffer.length < 10) return
        length = Number(wsBuffer.readBigUInt64BE(2))
        offset = 10
      }
      let mask = null
      if (masked) {
        if (wsBuffer.length < offset + 4) return
        mask = wsBuffer.subarray(offset, offset + 4)
        offset += 4
      }
      if (wsBuffer.length < offset + length) return
      const payload = Buffer.from(wsBuffer.subarray(offset, offset + length))
      wsBuffer = wsBuffer.subarray(offset + length)
      if (masked) {
        for (let i = 0; i < payload.length; i += 1) payload[i] ^= mask[i % 4]
      }
      if (opcode === 0x8) {
        socket.end()
        return
      }
      if (opcode === 0x9) {
        wsSend(socket, 0xa, payload)
        continue
      }
      if (opcode === 0x2 || opcode === 0x0) {
        fragments.push(payload)
        if (fin) {
          onMessage(Buffer.concat(fragments))
          fragments = []
        }
      }
    }
  })
}

server.on('upgrade', (req, socket) => {
  // WinHTTP closes the upgraded socket abruptly after each RFB session; keep
  // the long-lived fake server alive for the next test step.
  socket.on('error', () => {})
  const url = new URL(req.url, 'http://127.0.0.1')
  if (!/^\/api2\/json\/nodes\/[^/]+\/qemu\/[^/]+\/vncwebsocket$/.test(url.pathname)) {
    socket.write('HTTP/1.1 404 Not Found\r\n\r\n')
    socket.destroy()
    return
  }
  if (req.headers.authorization !== expectedToken) {
    socket.write('HTTP/1.1 401 Unauthorized\r\n\r\n')
    socket.destroy()
    return
  }
  if (url.searchParams.get('vncticket')?.startsWith('ticket-') !== true ||
      url.searchParams.get('port') !== '5900') {
    socket.write('HTTP/1.1 403 Forbidden\r\n\r\n')
    socket.destroy()
    return
  }
  const key = req.headers['sec-websocket-key']
  const accept = crypto.createHash('sha1')
    .update(`${key}258EAFA5-E914-47DA-95CA-C5AB0DC85B11`)
    .digest('base64')
  socket.write(
    'HTTP/1.1 101 Switching Protocols\r\n'
    + 'Upgrade: websocket\r\n'
    + 'Connection: Upgrade\r\n'
    + `Sec-WebSocket-Accept: ${accept}\r\n`
    + 'Sec-WebSocket-Protocol: binary\r\n\r\n',
  )
  startRfb(socket)
})

server.listen(port, '127.0.0.1', () => {
  process.stdout.write(`PVE_FAKE_LISTENING ${port}\n`)
})
