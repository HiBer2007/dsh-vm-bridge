// SPDX-License-Identifier: LGPL-3.0-only
// Copyright (C) 2026 HiBer2007
//
// Host-half tests for @local/dsh-vm-bridge. Two kinds of check:
//
//   * registrations against a fake ctx — 23 tools, mandatory purpose, projection,
//     commands, and the delegate route's shell replay;
//   * drift against the live kernel — the harness tool table must match the
//     kernel's own MCP catalog, and a real tool call must reach the mock backend.
//
// Run: node --test test/host.test.mjs   (set VMBRIDGE_KERNEL to override the exe)

import { test } from 'node:test'
import assert from 'node:assert/strict'
import { spawn, spawnSync } from 'node:child_process'
import { mkdtempSync, readFileSync, rmSync } from 'node:fs'
import { tmpdir } from 'node:os'
import path from 'node:path'
import { Readable } from 'node:stream'
import { fileURLToPath } from 'node:url'

const HERE = path.dirname(fileURLToPath(import.meta.url))
const KERNEL =
  process.env.VMBRIDGE_KERNEL ?? path.join(HERE, '..', '..', 'kernel', 'build', 'vmbridge.exe')

const { apply, inject, __internals } = await import('../index.js')

function fakeCtx(options = {}) {
  const state = {
    tools: [],
    commands: [],
    projections: [],
    promptSections: [],
    effects: [],
    routes: [],
    upgrades: [],
    injected: [],
    listeners: [],
  }
  const ctx = {
    effect(fn) {
      const dispose = fn()
      state.effects.push(dispose)
      return () => {}
    },
    on(name, handler) {
      state.listeners.push({ name, handler })
      return () => {}
    },
    tools: {
      register(definition) {
        state.tools.push(definition)
        return () => {}
      },
    },
    commands: {
      register(definition) {
        state.commands.push(definition)
        return () => {}
      },
    },
    sessionProjections: {
      register(unit) {
        state.projections.push(unit)
        return () => {}
      },
    },
    systemPrompt: {
      section(definition) {
        state.promptSections.push(definition)
        return () => {}
      },
    },
    inject(services, callback) {
      state.injected.push(services)
      const scope = {
        effect(fn) {
          const dispose = fn()
          state.effects.push(dispose)
          return () => {}
        },
        webServer: {
          register(route) {
            state.routes.push(route)
            return () => {}
          },
          registerUpgrade(route) {
            state.upgrades.push(route)
            return () => {}
          },
        },
      }
      callback(scope)
    },
    get(name) {
      if (name === 'connection') {
        return {
          requestRejection: () =>
            Object.prototype.hasOwnProperty.call(options, 'rejection') ? options.rejection : 401,
        }
      }
      if (name === 'shell') return undefined
      return undefined
    },
    timer: {
      interval(callback, delay) {
        state.effects.push(() => {})
        return () => {}
      },
    },
  }
  return { ctx, state }
}

function applyPlugin(overrides = {}, ctxOptions = {}) {
  const { ctx, state } = fakeCtx(ctxOptions)
  apply(ctx, { kernelPath: KERNEL, janitorIntervalMs: 0, ...overrides })
  return state
}

function fakeRequest({ method = 'POST', url = '/vm-bridge/backend/setup', body = '' } = {}) {
  const text =
    typeof body === 'string' || Buffer.isBuffer(body)
      ? body
      : JSON.stringify(body)
  const bytes = Buffer.isBuffer(text) ? text : Buffer.from(text, 'utf8')
  const request = Readable.from(bytes.length === 0 ? [] : [bytes])
  request.method = method
  request.url = url
  request.headers = { 'content-type': 'application/json' }
  return request
}

function fakeResponse() {
  const headers = {}
  const chunks = []
  let finished = false
  return {
    statusCode: 200,
    headers,
    get finished() {
      return finished
    },
    setHeader(name, value) {
      headers[String(name).toLowerCase()] = value
    },
    end(chunk) {
      if (chunk !== undefined) {
        chunks.push(Buffer.isBuffer(chunk) ? chunk : Buffer.from(String(chunk)))
      }
      finished = true
    },
    text() {
      return Buffer.concat(chunks).toString('utf8')
    },
    json() {
      return JSON.parse(Buffer.concat(chunks).toString('utf8'))
    },
  }
}

async function invokeRoute(state, routePath, options = {}) {
  const route = state.routes.find(entry => entry.path === routePath)
  assert.ok(route, `route ${routePath} must be registered`)
  const request = fakeRequest({ url: routePath, ...options })
  const response = fakeResponse()
  await route.handler(request, response)
  return response
}

function authorizedPlugin(overrides = {}) {
  return applyPlugin(overrides, { rejection: undefined })
}

test('registers exactly the kernel tool set with mandatory purposes', () => {
  const state = applyPlugin()
  assert.equal(state.tools.length, 23)

  const names = new Set()
  for (const definition of state.tools) {
    assert.ok(definition.name.startsWith('vm_'), definition.name)
    assert.ok(names.add(definition.name).size > 0, `duplicate tool ${definition.name}`)
    assert.equal(definition.parameters.type, 'object')
    assert.equal(definition.parameters.additionalProperties, false)
    assert.ok(definition.parameters.properties.purpose, `${definition.name} lacks purpose`)
    assert.ok(
      definition.parameters.required.includes('purpose'),
      `${definition.name} does not require purpose`,
    )
    assert.equal(typeof definition.execute, 'function')
    assert.equal(typeof definition.description, 'string')
    assert.ok(definition.description.length > 20, `${definition.name} description too short`)
  }
})

test('registers the mandatory, always-on sandbox-first system prompt', () => {
  // The prompt service is a hard dependency: without it the plugin must not
  // activate with a silently missing policy.
  assert.ok(inject.includes('systemPrompt'))

  const state = applyPlugin()
  assert.equal(state.promptSections.length, 1)
  const section = state.promptSections[0]
  assert.equal(section.name, __internals.SYSTEM_PROMPT_NAME)
  assert.equal(section.name, 'vm-bridge:sandbox-first')
  assert.equal(section.order, __internals.SYSTEM_PROMPT_ORDER)
  assert.equal(section.order, 550)
  assert.equal(section.text, __internals.SYSTEM_PROMPT_TEXT)
  assert.match(section.text, /优先在沙箱与虚拟机中进行测试与调试任务/)
  assert.equal(section.interpolate, false)
  assert.equal(section.complete, undefined, 'a policy section must not replace the whole prompt')
  assert.match(section.retirement, /\S/)

  // No user-facing config can disable the policy: even an unrelated config
  // object still registers the exact section.
  const configured = applyPlugin({ httpRoutes: false, kernelPath: 'not-the-kernel.exe' })
  assert.equal(configured.promptSections.length, 1)
  assert.deepEqual(configured.promptSections[0], section)
})

test('the harness tool table matches the kernel MCP catalog', async () => {
  const child = spawn(KERNEL, ['mcp'], { windowsHide: true })
  let buffer = ''
  const messages = []
  child.stdout.setEncoding('utf8')
  child.stdout.on('data', chunk => {
    buffer += chunk
    let newline
    while ((newline = buffer.indexOf('\n')) >= 0) {
      const line = buffer.slice(0, newline).trim()
      buffer = buffer.slice(newline + 1)
      if (line !== '') messages.push(JSON.parse(line))
    }
  })

  child.stdin.write(JSON.stringify({ jsonrpc: '2.0', id: 1, method: 'initialize', params: { protocolVersion: '2025-06-18', capabilities: {} } }) + '\n')
  child.stdin.write(JSON.stringify({ jsonrpc: '2.0', id: 2, method: 'tools/list', params: {} }) + '\n')

  const deadline = Date.now() + 15_000
  while (!messages.some(message => message.id === 2)) {
    if (Date.now() > deadline) throw new Error('kernel did not answer tools/list')
    await new Promise(resolve => setTimeout(resolve, 50))
  }
  child.stdin.end()
  child.kill()

  const listed = messages.find(message => message.id === 2).result.tools
  const kernelTools = new Map(listed.map(tool => [tool.name, tool]))
  const harnessTools = new Map(__internals.TOOLS.map(tool => [tool.name, tool]))

  assert.deepEqual([...harnessTools.keys()].sort(), [...kernelTools.keys()].sort())

  for (const [name, harness] of harnessTools) {
    const kernel = kernelTools.get(name)
    assert.deepEqual(
      Object.keys(harness.parameters.properties).sort(),
      Object.keys(kernel.inputSchema.properties).sort(),
      `${name}: property sets differ`,
    )
    assert.deepEqual(
      [...harness.parameters.required].sort(),
      [...kernel.inputSchema.required].sort(),
      `${name}: required sets differ`,
    )
  }
})

test('the projection folds tool calls into activity', () => {
  const unit = applyPlugin().projections[0]
  assert.equal(unit.key, 'vmBridge')

  let state = unit.init()
  state = unit.apply(state, {
    type: 'tool/call',
    time: 1000,
    data: { name: 'vm_start', callId: 'c1', arguments: JSON.stringify({ id: 'vm1', purpose: 'boot it' }) },
  })
  assert.equal(state.activity.length, 1)
  assert.equal(state.activity[0].status, 'running')
  assert.equal(state.activity[0].purpose, 'boot it')

  state = unit.apply(state, {
    type: 'tool/result',
    data: { message: { toolCallId: 'c1' } },
  })
  assert.equal(state.activity[0].status, 'ok')

  // Unrelated events keep the same reference.
  const same = unit.apply(state, { type: 'assistant/message', data: {} })
  assert.equal(same, state)

  // A cancelled turn does not leave a call running forever.
  state = unit.apply(state, {
    type: 'tool/call',
    time: 2000,
    data: { name: 'vm_list', callId: 'c2', arguments: '{}' },
  })
  state = unit.apply(state, { type: 'turn/end', data: {} })
  assert.ok(state.activity.every(entry => entry.status !== 'running'))
})

test('parameters translate to CLI flags', () => {
  assert.equal(__internals.flagName('expire_at'), 'expire-at')
  assert.equal(__internals.flagName('tags'), 'tag')
  assert.equal(__internals.flagName('confirm'), 'yes')
  assert.equal(__internals.flagName('double_click'), 'double')

  const tokens = __internals.paramsToArgv({ name: 'x', tags: ['a', 'b'], start: true, force: false })
  assert.deepEqual(tokens.sort(), ['--name', '--start', '--tag', '--tag', 'x', 'a', 'b'].sort())

  const extra = __internals.paramsToArgv({
    extra: { guest_os: 'windows11-64', vhv: true, legacy: false },
  })
  assert.deepEqual(extra, [
    '--extra', 'guest_os=windows11-64',
    '--extra', 'vhv',
    '--extra', 'legacy=false',
  ])
})

test('a tool call reaches the mock backend and is audited', async () => {
  const home = mkdtempSync(path.join(tmpdir(), 'vmbridge-plugin-'))
  try {
    const setup = spawnSync(KERNEL, ['setup', '--backend', 'mock'], {
      env: { ...process.env, VMBRIDGE_HOME: home },
      encoding: 'utf8',
    })
    assert.equal(setup.status, 0)

    const state = authorizedPlugin({ configDir: home })
    const byName = new Map(state.tools.map(definition => [definition.name, definition]))
    const exec = { agent: { session: { id: 'plugin-test-session' } } }

    const created = await byName.get('vm_create').execute(
      { name: 'plugin-demo', disposition: 'persistent', purpose: 'create from the plugin test' },
      exec,
    )
    assert.equal(created.name, 'plugin-demo')
    assert.ok(created.id)

    const listed = await byName.get('vm_list').execute({ purpose: 'verify visibility' }, exec)
    assert.equal(listed.total, 1)

    const started = await byName.get('vm_start').execute(
      { id: created.id, purpose: 'start it' },
      exec,
    )
    assert.equal(started.state, 'running')

    const audit = await byName.get('vm_audit_list').execute({ limit: 20, purpose: 'check' }, exec)
    const purposes = audit.records.map(record => record.purpose)
    assert.ok(purposes.includes('create from the plugin test'))

    // The console panel queries as its synthetic viewer session. Its state
    // payload must still expose the VM and the owning session's audit records;
    // the audit query must not be narrowed to that synthetic session id.
    const panel = await invokeRoute(state, '/vm-bridge/state', {
      method: 'GET',
      url: '/vm-bridge/state?session=ui:console',
      body: '',
    })
    assert.equal(panel.statusCode, 200)
    const panelState = panel.json()
    assert.equal(panelState.ok, true)
    assert.ok(panelState.data.vms.some(vm => vm.id === created.id))
    assert.ok(panelState.data.audit.some(record => record.purpose === 'create from the plugin test'))
    assert.equal(
      panelState.data.backends.find(item => item.id === 'mock')?.capabilities?.screenshot,
      'full',
    )

    const input = await byName.get('vm_input_send').execute(
      {
        id: created.id,
        move: '120,80',
        click: 'left',
        double_click: true,
        purpose: 'show a virtual pointer on the preview',
      },
      exec,
    )
    assert.equal(input.accepted, true)
    const pointerPanel = await invokeRoute(state, '/vm-bridge/state', {
      method: 'GET',
      url: '/vm-bridge/state?session=ui:console',
      body: '',
    })
    const pointer = pointerPanel.json().data.pointer_feedback.find(item => item.vm_id === created.id)
    assert.ok(pointer, 'a pointer action must create virtual pointer feedback')
    assert.equal(pointer.x, 120)
    assert.equal(pointer.y, 80)
    assert.deepEqual(pointer.gesture, { kind: 'click', count: 2 })
    assert.ok(pointer.expires_at > pointer.updated_at)
    const turnEnd = state.listeners.find(listener => listener.name === 'session/event')
    assert.ok(turnEnd, 'the plugin must listen for session turn end')
    turnEnd.handler({ id: 'plugin-test-session' }, { type: 'turn/end' })
    const cleared = await invokeRoute(state, '/vm-bridge/state', {
      method: 'GET',
      url: '/vm-bridge/state?session=ui:console',
      body: '',
    })
    assert.equal(cleared.json().data.pointer_feedback.some(item => item.vm_id === created.id), false)

    // Missing purpose is refused before the kernel is touched.
    await assert.rejects(
      () => byName.get('vm_list').execute({}, exec),
      /purpose/,
    )

    // A missing VM surfaces the kernel error code as JSON text.
    await assert.rejects(
      () => byName.get('vm_get').execute({ id: 'ffffffffffff', purpose: 'probe' }, exec),
      error => {
        const payload = JSON.parse(error.message)
        assert.equal(payload.error.code, 'NOT_FOUND')
        return true
      },
    )

    // Another session cannot see it.
    const other = { agent: { session: { id: 'other-session' } } }
    const otherList = await byName.get('vm_list').execute({ purpose: 'isolation' }, other)
    assert.equal(otherList.total, 0)
  } finally {
    rmSync(home, { recursive: true, force: true })
  }
})

test('session backend selection and live input payloads are validated strictly', () => {
  assert.deepEqual(
    __internals.parseBackendUsePayload({ session: ' session-a ', backend: ' hyperv ' }),
    { ok: true, session: 'session-a', clear: false, backend: 'hyperv' },
  )
  assert.deepEqual(
    __internals.parseBackendUsePayload({ session: 'session-a', clear: true }),
    { ok: true, session: 'session-a', clear: true, backend: '' },
  )
  for (const bad of [
    null,
    {},
    { session: 'session-a' },
    { session: 'session-a', backend: 'mock;whoami' },
    { session: 'session-a', backend: 'mock', clear: true },
    { session: 'bad\nsession', backend: 'mock' },
  ]) {
    assert.equal(__internals.parseBackendUsePayload(bad).ok, false)
  }

  const pointer = __internals.parseUiInput({
    move: '12,34',
    click: 'left',
    double_click: true,
    text: 'hello',
  })
  assert.deepEqual(pointer, {
    ok: true,
    tokens: ['--move', '12,34', '--click', 'left', '--double', '--text', 'hello'],
  })
  assert.deepEqual(
    __internals.parseUiInput({ wheel: '0,-3', key: 'Escape', combo: 'ctrl+c' }),
    { ok: true, tokens: ['--wheel', '0,-3', '--key', 'Escape', '--combo', 'ctrl+c'] },
  )
  for (const bad of [
    null,
    {},
    { double_click: true },
    { click: 'sideways' },
    { move: '12,34; calc' },
    { wheel: '∞,0' },
    { text: '中文' },
    { key: 'x;whoami' },
  ]) {
    assert.equal(__internals.parseUiInput(bad).ok, false)
  }
})

test('session-scoped state and actions isolate backends and support live input', async () => {
  const home = mkdtempSync(path.join(tmpdir(), 'vmbridge-session-ui-'))
  try {
    const setup = spawnSync(KERNEL, ['setup', '--backend', 'mock'], {
      env: { ...process.env, VMBRIDGE_HOME: home },
      encoding: 'utf8',
    })
    assert.equal(setup.status, 0)

    const state = authorizedPlugin({ configDir: home })
    const byName = new Map(state.tools.map(definition => [definition.name, definition]))
    const execA = { agent: { session: { id: 'session-a' } } }
    const execB = { agent: { session: { id: 'session-b' } } }

    const useA = await byName.get('vm_backend_use').execute(
      { backend: 'hyperv', purpose: 'use a session-specific default' },
      execA,
    )
    assert.equal(useA.active_backend, 'hyperv')
    assert.equal(useA.source, 'session')
    assert.equal(useA.global_backend, 'mock')

    const statusA = await byName.get('vm_backend_status').execute(
      { purpose: 'check session A default' },
      execA,
    )
    assert.equal(statusA.id, 'hyperv')
    assert.equal(statusA.active, true)
    assert.equal(statusA.source, 'session')
    const statusB = await byName.get('vm_backend_status').execute(
      { purpose: 'check session B default' },
      execB,
    )
    assert.equal(statusB.id, 'mock')
    assert.equal(statusB.active, true)
    assert.equal(statusB.source, 'global')

    // Session A's default is hyperv, but one operation can use mock. Session B
    // keeps the global mock default throughout.
    const vmForA = await byName.get('vm_create').execute(
      {
        name: 'session-a-vm',
        disposition: 'persistent',
        backend: 'mock',
        purpose: 'override the session backend for this create',
      },
      execA,
    )
    assert.equal(vmForA.backend, 'mock')
    assert.equal(vmForA.owner_session, 'session-a')
    await byName.get('vm_start').execute({ id: vmForA.id, purpose: 'run for live input' }, execA)
    const vmForB = await byName.get('vm_create').execute(
      { name: 'session-b-vm', disposition: 'persistent', purpose: 'use global default' },
      execB,
    )
    assert.equal(vmForB.backend, 'mock')
    assert.equal(vmForB.owner_session, 'session-b')

    const stateForA = await invokeRoute(state, '/vm-bridge/state', {
      method: 'GET',
      url: '/vm-bridge/state?session=session-a',
      body: '',
    })
    const dataA = stateForA.json().data
    assert.equal(dataA.session, 'session-a')
    assert.equal(dataA.backend.id, 'hyperv')
    assert.equal(dataA.backend_source, 'session')
    assert.equal(dataA.global_backend, 'mock')
    assert.equal(dataA.session_backend, 'hyperv')
    assert.deepEqual(dataA.session_vms.map(vm => vm.id), [vmForA.id])
    assert.ok(dataA.vms.some(vm => vm.id === vmForB.id), 'console inventory keeps all VMs')

    const compactA = await invokeRoute(state, '/vm-bridge/state', {
      method: 'GET',
      url: '/vm-bridge/state?session=session-a&compact=1',
      body: '',
    })
    const compactData = compactA.json().data
    assert.equal(compactData.backend.id, 'hyperv')
    assert.equal(compactData.backend_source, 'session')
    assert.deepEqual(compactData.session_vms.map(vm => vm.id), [vmForA.id])
    assert.deepEqual(compactData.vms, [])
    assert.deepEqual(compactData.presets, [])
    assert.deepEqual(compactData.grants, [])
    assert.deepEqual(compactData.audit, [])
    assert.ok(compactData.backends.length > 0)

    const input = await invokeRoute(state, '/vm-bridge/action', {
      method: 'POST',
      url: '/vm-bridge/action',
      body: JSON.stringify({
        session: 'session-a',
        id: vmForA.id,
        action: 'input',
        input: { move: '12,34', click: 'left' },
      }),
    })
    assert.equal(input.statusCode, 200)
    assert.equal(input.json().ok, true)
    assert.equal(input.json().data.accepted, true)

    const afterInput = await invokeRoute(state, '/vm-bridge/state', {
      method: 'GET',
      url: '/vm-bridge/state?session=session-a',
      body: '',
    })
    const pointer = afterInput.json().data.pointer_feedback.find(item => item.vm_id === vmForA.id)
    assert.equal(pointer.x, 12)
    assert.equal(pointer.y, 34)
    assert.deepEqual(pointer.gesture, { kind: 'click', count: 1 })

    const badInput = await invokeRoute(state, '/vm-bridge/action', {
      method: 'POST',
      url: '/vm-bridge/action',
      body: JSON.stringify({
        session: 'session-a',
        id: vmForA.id,
        action: 'input',
        input: { move: '12,34; calc' },
      }),
    })
    assert.equal(badInput.statusCode, 400)
    assert.equal(badInput.json().error.code, 'INVALID_ARGUMENT')

    const clearA = await invokeRoute(state, '/vm-bridge/backend/use', {
      method: 'POST',
      url: '/vm-bridge/backend/use',
      body: JSON.stringify({ session: 'session-a', clear: true }),
    })
    assert.equal(clearA.statusCode, 200)
    assert.equal(clearA.json().ok, true)
    assert.equal(clearA.json().data.source, 'global')
    assert.equal(clearA.json().data.active_backend, 'mock')
    assert.equal(clearA.json().data.session_backend, null)

    const chooseA = await invokeRoute(state, '/vm-bridge/backend/use', {
      method: 'POST',
      url: '/vm-bridge/backend/use',
      body: JSON.stringify({ session: 'session-a', backend: 'hyperv' }),
    })
    assert.equal(chooseA.json().data.source, 'session')
    assert.equal(chooseA.json().data.active_backend, 'hyperv')
    const afterChoose = await invokeRoute(state, '/vm-bridge/state', {
      method: 'GET',
      url: '/vm-bridge/state?session=session-a',
      body: '',
    })
    assert.equal(afterChoose.json().data.backend.id, 'hyperv')
    assert.equal(afterChoose.json().data.backend_source, 'session')

    const badBackend = await invokeRoute(state, '/vm-bridge/backend/use', {
      method: 'POST',
      url: '/vm-bridge/backend/use',
      body: JSON.stringify({ session: 'session-a', backend: 'mock;whoami' }),
    })
    assert.equal(badBackend.statusCode, 400)
    assert.equal(badBackend.json().error.code, 'INVALID_ARGUMENT')
    const wrongMethod = await invokeRoute(state, '/vm-bridge/backend/use', {
      method: 'GET',
      url: '/vm-bridge/backend/use',
      body: '',
    })
    assert.equal(wrongMethod.statusCode, 405)
  } finally {
    rmSync(home, { recursive: true, force: true })
  }
})

test('delegate elevation reports a clear failure without a shell executor', async () => {
  const home = mkdtempSync(path.join(tmpdir(), 'vmbridge-delegate-'))
  try {
    const state = applyPlugin({ configDir: home })
    const elevate = state.tools.find(definition => definition.name === 'vm_privilege_elevate')
    await assert.rejects(
      () =>
        elevate.execute(
          { mode: 'delegate', op_ref: 'doesnotexist', purpose: 'probe' },
          { agent: { session: { id: 'delegate-test' } } },
        ),
      /op_ref|NOT_FOUND|ELEVATION|DELEGATE|Unknown/,
    )
  } finally {
    rmSync(home, { recursive: true, force: true })
  }
})

test('commands and routes are registered', () => {
  const state = applyPlugin()
  const commandNames = state.commands.map(command => command.name)
  assert.deepEqual(commandNames.sort(), ['vm', 'vm-backend', 'vm-grant'])
  for (const command of state.commands) {
    assert.match(command.name, /^[a-z][a-z0-9_-]*$/)
  }

  const paths = state.routes.map(route => route.path)
  assert.deepEqual(paths.sort(), [
    '/vm-bridge/action',
    '/vm-bridge/backend/setup',
    '/vm-bridge/backend/use',
    '/vm-bridge/screenshot',
    '/vm-bridge/state',
  ])
  assert.deepEqual(state.upgrades.map(route => route.path), ['/vm-bridge/screenshot/stream'])
})

test('backend setup input is validated, translated to kernel flags and scrubbed', () => {
  const parsed = __internals.parseSetupPayload({
    backend: ' pve ',
    endpoint: ' https://pve.example.test:8006 ',
    token: ' user@pam!test=secret-value ',
    node: ' pve-node-1 ',
    storage: ' local-lvm ',
    'import-storage': ' local ',
    bridge: ' vmbr0 ',
    insecure: false,
  })
  assert.equal(parsed.ok, true)
  assert.equal(parsed.backend, 'pve')
  assert.deepEqual(parsed.fields, {
    endpoint: 'https://pve.example.test:8006',
    token: 'user@pam!test=secret-value',
    node: 'pve-node-1',
    storage: 'local-lvm',
    'import-storage': 'local',
    bridge: 'vmbr0',
    insecure: false,
  })
  assert.deepEqual(__internals.buildSetupTokens(parsed.backend, parsed.fields), [
    'setup',
    '--backend',
    'pve',
    '--endpoint',
    'https://pve.example.test:8006',
    '--token',
    'user@pam!test=secret-value',
    '--node',
    'pve-node-1',
    '--storage',
    'local-lvm',
    '--bridge',
    'vmbr0',
    '--import-storage',
    'local',
    '--insecure=0',
  ])
  assert.equal(
    __internals.buildSetupTokens('pve', { ...parsed.fields, insecure: true }).at(-1),
    '--insecure=1',
  )
  assert.deepEqual(__internals.buildSetupTokens('hyperv', {}), ['setup', '--backend', 'hyperv'])

  for (const bad of [
    null,
    [],
    { backend: '' },
    { backend: '--token' },
    { backend: 'mock', token: 42 },
    { backend: 'mock', insecure: 'true' },
  ]) {
    const rejected = __internals.parseSetupPayload(bad)
    assert.equal(rejected.ok, false)
    assert.equal(rejected.error.code, 'INVALID_ARGUMENT')
  }

  const secret = 'user@pam!test=do-not-leak'
  const scrubbed = __internals.scrubSetupValue({
    code: 'KERNEL_ERROR',
    command: `vmbridge setup --backend pve --token ${secret}`,
    message: `failed with ${secret}`,
    nested: { detail: [`prefix ${secret} suffix`], value: secret },
  }, [secret])
  assert.equal('command' in scrubbed, false)
  assert.equal('command' in scrubbed.nested, false)
  assert.ok(!JSON.stringify(scrubbed).includes(secret))
  assert.equal(scrubbed.message, 'failed with [redacted]')
})

test('backend setup route requires an authenticated POST and validates input', async () => {
  const unauthorized = applyPlugin()
  const rejected = await invokeRoute(unauthorized, '/vm-bridge/backend/setup', {
    body: { backend: 'mock' },
  })
  assert.equal(rejected.statusCode, 401)
  assert.match(rejected.text(), /authenticated browser session required/)

  const state = authorizedPlugin()
  const wrongMethod = await invokeRoute(state, '/vm-bridge/backend/setup', { method: 'GET' })
  assert.equal(wrongMethod.statusCode, 405)
  assert.equal(wrongMethod.json().error.code, 'METHOD_NOT_ALLOWED')

  for (const [body, expected] of [
    ['{not json', /valid JSON/],
    [{}, /backend is required/],
    [{ backend: '--token' }, /unsupported characters/],
    [{ backend: 'mock', token: 123 }, /token must be a string/],
    [{ backend: 'mock', insecure: 'yes' }, /insecure must be a boolean/],
  ]) {
    const response = await invokeRoute(state, '/vm-bridge/backend/setup', { body })
    assert.equal(response.statusCode, 400)
    const envelope = response.json()
    assert.equal(envelope.ok, false)
    assert.equal(envelope.error.code, 'INVALID_ARGUMENT')
    assert.match(envelope.error.message, expected)
  }

  const tooLarge = await invokeRoute(state, '/vm-bridge/backend/setup', {
    body: Buffer.alloc(70 * 1024, 0x20),
  })
  assert.equal(tooLarge.statusCode, 413)
  assert.equal(tooLarge.json().error.code, 'PAYLOAD_TOO_LARGE')
})

test('backend setup route persists PVE settings and never returns the token', async () => {
  const home = mkdtempSync(path.join(tmpdir(), 'vmbridge-setup-'))
  try {
    const state = authorizedPlugin({ configDir: home })
    const secret = 'user@pam!plugin-test=secret-token-4d3c2b1a'
    const response = await invokeRoute(state, '/vm-bridge/backend/setup', {
      body: {
        backend: 'pve',
        endpoint: 'https://pve.example.test:8006',
        token: secret,
        node: 'pve-node-1',
        storage: 'local-zfs',
        'import-storage': 'local',
        bridge: 'vmbr1',
        insecure: true,
      },
    })
    assert.equal(response.statusCode, 200)
    assert.ok(!response.text().includes(secret))
    const envelope = response.json()
    assert.equal(envelope.ok, true)
    assert.equal(envelope.data.active_backend, 'pve')
    assert.equal(envelope.data.backend.id, 'pve')
    assert.equal(envelope.data.backend.available, true)
    assert.ok(Array.isArray(envelope.data.warnings))

    const stateResponse = await invokeRoute(state, '/vm-bridge/state', {
      method: 'GET',
      body: '',
    })
    assert.equal(stateResponse.statusCode, 200)
    assert.ok(!stateResponse.text().includes(secret))
    const stateEnvelope = stateResponse.json()
    assert.equal(stateEnvelope.ok, true)
    assert.equal(stateEnvelope.data.backend.id, 'pve')

    // An empty token on a later save keeps the stored credential.
    const followUp = await invokeRoute(state, '/vm-bridge/backend/setup', {
      body: { backend: 'pve', insecure: false },
    })
    assert.equal(followUp.json().ok, true)
    assert.equal(followUp.json().data.backend.available, true)
    assert.ok(!followUp.text().includes(secret))

    // Kernel failures keep the kernel's code/message and never echo the token.
    const badSecret = 'user@pam!bad=must-not-leak-998877'
    const failure = await invokeRoute(state, '/vm-bridge/backend/setup', {
      body: { backend: 'not-a-backend', token: badSecret },
    })
    assert.equal(failure.statusCode, 200)
    assert.ok(!failure.text().includes(badSecret))
    const failureEnvelope = failure.json()
    assert.equal(failureEnvelope.ok, false)
    assert.equal(failureEnvelope.error.code, 'INVALID_ARGUMENT')
    assert.match(failureEnvelope.error.message, /Unknown backend/)
    assert.equal('command' in failureEnvelope.error, false)
  } finally {
    rmSync(home, { recursive: true, force: true })
  }
})

test('plugin metadata stays aligned, user-facing and free of duplicated GUI copy', () => {
  const load = name => JSON.parse(readFileSync(new URL(`../locale/${name}`, import.meta.url), 'utf8'))
  const zhLocale = load('zh-CN.json')
  const enLocale = load('en.json')
  const paths = (value, prefix = '') => {
    if (value === null || typeof value !== 'object' || Array.isArray(value)) return [prefix]
    return Object.entries(value).flatMap(([key, item]) =>
      paths(item, prefix === '' ? key : `${prefix}.${key}`))
  }
  assert.deepEqual(paths(zhLocale).sort(), paths(enLocale).sort())
  for (const locale of [zhLocale, enLocale]) {
    // Only the metadata DSH actually consumes lives here; the GUI copy belongs
    // to the client dictionaries and is covered by the render tests.
    assert.deepEqual(Object.keys(locale).sort(), ['meta'])
    assert.equal(typeof locale.meta.title, 'string')
    assert.ok(locale.meta.title.length > 0)
    assert.equal(typeof locale.meta.description, 'string')
    assert.ok(locale.meta.description.length > 20)
    assert.equal(locale.meta.detail, 'docs/DETAIL.md')
  }
})

test('virtual pointer feedback keeps DSH-style per-window owner lifetimes', () => {
  const {
    POINTER_STAY_MS,
    pointerGestureFromResult,
    recordPointerFeedback,
    clearPointerFeedbackOwner,
    listPointerFeedback,
    pointerFeedbackForVm,
  } = __internals
  const board = new Map()
  const moveClick = {
    events: [
      { kind: 'move', x: 10, y: 20 },
      { kind: 'click', x: 10, y: 20, double: true, button: 'left' },
    ],
  }
  assert.deepEqual(pointerGestureFromResult(moveClick), {
    x: 10,
    y: 20,
    gesture: { kind: 'click', count: 2 },
  })
  assert.equal(pointerGestureFromResult({ events: [{ kind: 'text', text: 'hi', x: 0, y: 0 }] }), null)
  assert.equal(pointerGestureFromResult({ events: [{ kind: 'wheel', x: 5, y: 7, dx: 0, dy: -3 }] }).gesture.kind, 'wheel')

  recordPointerFeedback(board, 'session-a', 'vm-1', moveClick, 1000)
  const afterA = pointerFeedbackForVm(board, 'vm-1', 1000)
  assert.equal(afterA.owners, undefined)
  assert.equal(afterA.expires_at, 1000 + POINTER_STAY_MS)
  assert.deepEqual(afterA.gesture, { kind: 'click', count: 2 })

  recordPointerFeedback(board, 'session-b', 'vm-1', { events: [{ kind: 'wheel', x: 30, y: 40, dx: 1, dy: 2 }] }, 2000)
  const shared = pointerFeedbackForVm(board, 'vm-1', 2000)
  assert.equal(shared.x, 30)
  assert.deepEqual(shared.gesture, { kind: 'wheel', dx: 1, dy: 2 })
  assert.ok(shared.expires_at >= 2000 + POINTER_STAY_MS)

  const changed = clearPointerFeedbackOwner(board, 'session-a', 3000)
  assert.deepEqual(changed, ['vm-1'])
  assert.ok(pointerFeedbackForVm(board, 'vm-1', 3000), 'another owner still holds the shared pointer')
  clearPointerFeedbackOwner(board, 'session-b', 3000)
  assert.equal(pointerFeedbackForVm(board, 'vm-1', 3000), null)
  assert.equal(listPointerFeedback(board, 3000).length, 0)
})
