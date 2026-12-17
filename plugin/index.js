// @local/dsh-vm-bridge — Host half.
//
// The kernel (`vmbridge.exe`) owns every VM operation: sessions, grants, preset
// disks, screen capture, input injection and the privilege gate. This row only
// exposes it to the harness:
//
//   * 23 `vm_*` tools, each carrying a mandatory `purpose`;
//   * a `vmBridge` session projection folding tool activity for the UI;
//   * authenticated `/vm-bridge/*` routes for the management pages;
//   * the `delegate` elevation route, replayed through `ctx.shell` so the
//     execution-privilege selector can run the kernel elevated.
//
// Nothing here re-implements VM logic: every action becomes a kernel command, so
// the CLI, MCP and plugin channels cannot drift apart.

import { spawn } from 'node:child_process'
import fs from 'node:fs'
import os from 'node:os'
import path from 'node:path'
import { fileURLToPath } from 'node:url'
import { startScreenshotStream } from './screenshot-stream.js'

export const inject = ['tools', 'commands', 'sessionProjections', 'timer', 'systemPrompt']

const PLUGIN_DIR = path.dirname(fileURLToPath(import.meta.url))
const PROJECTION_KEY = 'vmBridge'
const PROJECTION_VERSION = 1
const DEFAULT_TIMEOUT_MS = 120_000
const JANITOR_DEFAULT_MS = 5 * 60 * 1000
const PURPOSE_MAX = 120
const ACTIVITY_LIMIT = 20
const POINTER_STAY_MS = 30_000
const SYSTEM_PROMPT_NAME = 'vm-bridge:sandbox-first'
const SYSTEM_PROMPT_ORDER = 550
const SYSTEM_PROMPT_TEXT =
  '优先在沙箱与虚拟机中进行测试与调试任务：先在隔离环境中复现、运行测试和调试，'
  + '避免直接在宿主机上运行待测代码或修改宿主机环境。'
  + '当前环境没有可用的沙箱或虚拟机时，先明确说明这一限制，再选择风险最低的替代方式。'

// ---------------------------------------------------------------------------
// Kernel invocation
// ---------------------------------------------------------------------------

function isRecord(value) {
  return value !== null && typeof value === 'object' && !Array.isArray(value)
}

/** Thrown for any kernel failure; the message is a JSON payload the model can read. */
class KernelError extends Error {
  constructor(payload) {
    super(JSON.stringify({ ok: false, error: payload }))
    this.name = 'KernelError'
    this.code = payload.code
    this.payload = payload
  }
}

function resolveKernelPath(config) {
  const candidates = []
  if (typeof config.kernelPath === 'string' && config.kernelPath.trim() !== '') {
    candidates.push(config.kernelPath.trim())
  }
  candidates.push(path.join(PLUGIN_DIR, 'bin', 'vmbridge.exe'))
  candidates.push(path.join(PLUGIN_DIR, '..', 'kernel', 'build', 'vmbridge.exe'))
  candidates.push(path.join(PLUGIN_DIR, '..', 'kernel', 'build', 'RelWithDebInfo', 'vmbridge.exe'))
  candidates.push(path.join(PLUGIN_DIR, '..', 'kernel', 'build', 'Release', 'vmbridge.exe'))
  candidates.push(path.join(PLUGIN_DIR, '..', 'kernel', 'build-vs', 'RelWithDebInfo', 'vmbridge.exe'))
  candidates.push(path.join(PLUGIN_DIR, '..', 'kernel', 'build-vs', 'Release', 'vmbridge.exe'))
  for (const candidate of candidates) {
    try {
      if (fs.statSync(candidate).isFile()) return candidate
    } catch {
      // keep looking
    }
  }
  return undefined
}

function parseEnvelope(text) {
  const lines = String(text ?? '').split(/\r?\n/).filter(line => line.trim() !== '')
  for (let index = lines.length - 1; index >= 0; index -= 1) {
    const line = lines[index].trim()
    if (!line.startsWith('{')) continue
    try {
      const parsed = JSON.parse(line)
      if (isRecord(parsed) && typeof parsed.ok === 'boolean') return parsed
    } catch {
      // not the envelope; keep scanning upwards
    }
  }
  return undefined
}

/**
 * Runs one kernel command and resolves with the envelope, or a synthetic failure
 * envelope when the process could not run at all.
 */
function spawnKernel(kernelPath, tokens, options) {
  const args = [...tokens, '--json']
  const includeCommand = options.redactCommand !== true
  if (options.session !== undefined && options.session !== '') {
    args.push('--session', options.session)
  }
  if (options.configDir !== undefined && options.configDir !== '') {
    args.push('--config-dir', options.configDir)
  }

  return new Promise(resolve => {
    let settled = false
    const finish = value => {
      if (settled) return
      settled = true
      resolve(value)
    }

    let child
    try {
      child = spawn(kernelPath, args, {
        windowsHide: true,
        env: { ...process.env, VMBRIDGE_DSH: '1', VMBRIDGE_SESSION: options.session ?? '' },
      })
    } catch (error) {
      finish({ ok: false, error: { code: 'KERNEL_UNAVAILABLE', message: String(error) } })
      return
    }

    let stdout = ''
    let stderr = ''
    child.stdout?.setEncoding('utf8')
    child.stderr?.setEncoding('utf8')
    child.stdout?.on('data', chunk => {
      stdout += chunk
    })
    child.stderr?.on('data', chunk => {
      stderr += chunk
    })

    const timer = setTimeout(() => {
      try {
        child.kill()
      } catch {
        // already gone
      }
      finish({
        ok: false,
        error: {
          code: 'KERNEL_TIMEOUT',
          message: `vmbridge did not finish within ${options.timeoutMs ?? DEFAULT_TIMEOUT_MS} ms`,
          ...(includeCommand ? { command: tokens.join(' ') } : {}),
        },
      })
    }, options.timeoutMs ?? DEFAULT_TIMEOUT_MS)

    child.on('error', error => {
      clearTimeout(timer)
      finish({ ok: false, error: { code: 'KERNEL_UNAVAILABLE', message: String(error) } })
    })
    child.on('close', code => {
      clearTimeout(timer)
      const parsed = parseEnvelope(stdout)
      if (parsed !== undefined) {
        finish(parsed)
        return
      }
      finish({
        ok: false,
        error: {
          code: 'KERNEL_ERROR',
          message: stderr.trim() || `vmbridge exited with code ${code} and printed no envelope`,
          ...(includeCommand ? { command: tokens.join(' ') } : {}),
          exit_code: code,
        },
      })
    })
  })
}

// ---------------------------------------------------------------------------
// Backend setup request handling (management UI -> kernel `setup`)
// ---------------------------------------------------------------------------

const SETUP_STRING_FIELDS = ['endpoint', 'token', 'node', 'storage', 'bridge', 'import-storage']
const SETUP_BODY_LIMIT = 64 * 1024

function invalidSetup(message) {
  return { ok: false, error: { code: 'INVALID_ARGUMENT', message } }
}

/**
 * Validate the small JSON shape accepted by POST /vm-bridge/backend/setup.
 * Backend ids are still checked against the kernel's registry by the kernel
 * itself; this only rejects shapes that cannot become a safe argv.
 */
function parseSetupPayload(payload) {
  if (!isRecord(payload)) return invalidSetup('setup body must be a JSON object')
  if (typeof payload.backend !== 'string' || payload.backend.trim() === '') {
    return invalidSetup('backend is required')
  }
  const backend = payload.backend.trim()
  if (backend.length > 64 || !/^[A-Za-z0-9][A-Za-z0-9._-]*$/.test(backend)) {
    return invalidSetup('backend contains unsupported characters')
  }

  const fields = {}
  for (const key of SETUP_STRING_FIELDS) {
    const value = payload[key]
    if (value === undefined || value === null || value === '') continue
    if (typeof value !== 'string') return invalidSetup(`${key} must be a string`)
    if (value.length > 4096 || value.includes('\0')) {
      return invalidSetup(`${key} is invalid or too long`)
    }
    const trimmed = value.trim()
    if (trimmed !== '') fields[key] = trimmed
  }

  if (payload.insecure !== undefined && payload.insecure !== null) {
    if (typeof payload.insecure !== 'boolean') {
      return invalidSetup('insecure must be a boolean')
    }
    fields.insecure = payload.insecure
  }
  return { ok: true, backend, fields }
}

function buildSetupTokens(backend, fields) {
  const tokens = ['setup', '--backend', backend]
  for (const key of SETUP_STRING_FIELDS) {
    if (typeof fields[key] === 'string' && fields[key] !== '') {
      tokens.push(`--${key}`, fields[key])
    }
  }
  if (typeof fields.insecure === 'boolean') {
    // `--insecure` is a kernel switch, so a bare `--insecure false` would not
    // clear it. The `=0`/`=1` form is parsed as an option and persisted as 0/1.
    tokens.push(`--insecure=${fields.insecure ? '1' : '0'}`)
  }
  return tokens
}

/**
 * Deep-copy a kernel payload for the browser while dropping any `command`
 * fields and replacing every occurrence of the submitted token.
 */
function scrubSetupValue(value, secrets, seen = new WeakSet()) {
  if (typeof value === 'string') {
    let out = value
    for (const secret of secrets) {
      if (typeof secret === 'string' && secret !== '') {
        out = out.split(secret).join('[redacted]')
      }
    }
    return out
  }
  if (value === null || typeof value !== 'object') return value
  if (seen.has(value)) return null
  seen.add(value)
  if (Array.isArray(value)) {
    return value.map(item => scrubSetupValue(item, secrets, seen))
  }
  const out = {}
  for (const [key, item] of Object.entries(value)) {
    if (key.toLowerCase() === 'command') continue
    let safeKey = key
    for (const secret of secrets) {
      if (typeof secret === 'string' && secret !== '') {
        safeKey = safeKey.split(secret).join('[redacted]')
      }
    }
    if (safeKey === '__proto__' || safeKey === 'constructor' || safeKey === 'prototype') {
      continue
    }
    out[safeKey] = scrubSetupValue(item, secrets, seen)
  }
  return out
}

function normalizeSessionId(value) {
  if (typeof value !== 'string') return undefined
  const session = value.trim()
  if (session === '' || session.length > 200 || /[\0\r\n]/.test(session)) return undefined
  return session
}

/**
 * Validate the session-backend route. `clear` drops a session override;
 * otherwise a backend id is required. The kernel still validates that the id
 * names a registered backend.
 */
function parseBackendUsePayload(payload) {
  if (!isRecord(payload)) return invalidSetup('backend selection body must be a JSON object')
  const session = normalizeSessionId(payload.session)
  if (session === undefined) return invalidSetup('session is required')
  if (payload.clear !== undefined && typeof payload.clear !== 'boolean') {
    return invalidSetup('clear must be a boolean')
  }
  const clear = payload.clear === true
  const backend = typeof payload.backend === 'string' ? payload.backend.trim() : ''
  if (payload.backend !== undefined && payload.backend !== null && typeof payload.backend !== 'string') {
    return invalidSetup('backend must be a string')
  }
  if (clear && backend !== '') return invalidSetup('use either backend or clear, not both')
  if (!clear) {
    if (backend === '') return invalidSetup('backend is required')
    if (backend.length > 64 || !/^[A-Za-z0-9][A-Za-z0-9._-]*$/.test(backend)) {
      return invalidSetup('backend contains unsupported characters')
    }
  }
  return { ok: true, session, clear, backend }
}

/**
 * Turn one live-preview interaction into the restricted subset of kernel
 * `input send` flags the browser UI may use. This is intentionally narrow:
 * no arbitrary option names or raw command text reach argv.
 */
function parseUiInput(value) {
  if (!isRecord(value)) return { ok: false, message: 'input must be a JSON object' }
  const tokens = []
  let actions = 0

  if (value.move !== undefined) {
    if (typeof value.move !== 'string' || !/^\d{1,5},\d{1,5}$/.test(value.move)) {
      return { ok: false, message: 'move must be x,y coordinates' }
    }
    tokens.push('--move', value.move)
    actions += 1
  }

  let hasClick = false
  if (value.click !== undefined) {
    if (!['left', 'middle', 'right'].includes(value.click)) {
      return { ok: false, message: 'click must be left, middle or right' }
    }
    tokens.push('--click', value.click)
    hasClick = true
    actions += 1
  }

  if (value.double_click !== undefined && typeof value.double_click !== 'boolean') {
    return { ok: false, message: 'double_click must be a boolean' }
  }
  if (value.double_click === true) {
    if (!hasClick) return { ok: false, message: 'double_click needs click' }
    tokens.push('--double')
  }

  if (value.wheel !== undefined) {
    if (typeof value.wheel !== 'string' || !/^-?\d{1,4},-?\d{1,4}$/.test(value.wheel)) {
      return { ok: false, message: 'wheel must be dx,dy steps' }
    }
    tokens.push('--wheel', value.wheel)
    actions += 1
  }

  if (value.text !== undefined) {
    if (typeof value.text !== 'string' || value.text.length < 1 || value.text.length > 512
        || !/^[\x20-\x7E]+$/.test(value.text)) {
      return { ok: false, message: 'text must be 1-512 printable ASCII characters' }
    }
    tokens.push('--text', value.text)
    actions += 1
  }

  if (value.key !== undefined) {
    if (typeof value.key !== 'string' || !/^[A-Za-z0-9+_-]{1,32}$/.test(value.key)) {
      return { ok: false, message: 'key is invalid' }
    }
    tokens.push('--key', value.key)
    actions += 1
  }

  if (value.combo !== undefined) {
    if (typeof value.combo !== 'string' || !/^[A-Za-z0-9+_-]{1,64}$/.test(value.combo)) {
      return { ok: false, message: 'combo is invalid' }
    }
    tokens.push('--combo', value.combo)
    actions += 1
  }

  if (actions === 0) return { ok: false, message: 'input needs at least one action' }
  return { ok: true, tokens }
}

// ---------------------------------------------------------------------------
// Arguments → CLI flags (identical vocabulary to the kernel's MCP server)
// ---------------------------------------------------------------------------

const FLAG_ALIASES = new Map([
  ['tags', 'tag'],
  ['vm_id', 'vm'],
  ['confirm', 'yes'],
  ['from_vm', 'from-vm'],
  ['expire_at', 'expire-at'],
  ['op_ref', 'op-ref'],
  ['min_size', 'min-size'],
  ['max_size', 'max-size'],
  ['out_dir', 'out-dir'],
  ['interval_ms', 'interval-ms'],
  ['double_click', 'double'],
])

function flagName(key) {
  const alias = FLAG_ALIASES.get(key)
  if (alias !== undefined) return alias
  return key.replaceAll('_', '-')
}

function paramsToArgv(params) {
  const tokens = []
  if (!isRecord(params)) return tokens
  for (const [key, value] of Object.entries(params)) {
    if (value === null || value === undefined) continue
    const flag = `--${flagName(key)}`
    if (typeof value === 'boolean') {
      if (value) tokens.push(flag)
      continue
    }
    if (Array.isArray(value)) {
      for (const item of value) {
        if (item === null || item === undefined) continue
        tokens.push(flag, typeof item === 'string' ? item : JSON.stringify(item))
      }
      continue
    }
    if (flag === '--extra' && isRecord(value)) {
      for (const [extraKey, extraValue] of Object.entries(value)) {
        if (extraValue === null || extraValue === undefined) continue
        if (typeof extraValue === 'boolean') {
          tokens.push(flag, extraValue ? extraKey : `${extraKey}=false`)
        } else {
          tokens.push(flag, `${extraKey}=${extraValue}`)
        }
      }
      continue
    }
    tokens.push(flag, typeof value === 'string' ? value : JSON.stringify(value))
  }
  return tokens
}

function requirePurpose(params) {
  if (!isRecord(params)) throw new Error('vm-bridge: tool arguments must be an object')
  const purpose = params.purpose
  if (typeof purpose !== 'string' || purpose.trim() === '') {
    throw new Error(
      'vm-bridge: every tool call must include `purpose` — one line explaining what this '
        + 'operation is for (max 120 characters).',
    )
  }
  if (purpose.length > PURPOSE_MAX) {
    throw new Error(`vm-bridge: \`purpose\` must be at most ${PURPOSE_MAX} characters`)
  }
}

// ---------------------------------------------------------------------------
// Tool catalog
// ---------------------------------------------------------------------------

const PURPOSE_PROPERTY = {
  type: 'string',
  minLength: 1,
  maxLength: PURPOSE_MAX,
  description:
    'Short human summary of why this operation is happening. Shown in the tool call UI and '
    + 'written to the audit trail.',
}

function schema(properties, required) {
  return {
    type: 'object',
    additionalProperties: false,
    properties: { ...properties, purpose: PURPOSE_PROPERTY },
    required: ['purpose', ...required],
  }
}

// Every tool returns the kernel's data payload. The value is already bounded by
// the kernel, so the renderer only guards against a runaway dump.
const RESULT_RENDER_LIMIT = 4000

function renderValue(value) {
  let text
  try {
    text = typeof value === 'string' ? value : JSON.stringify(value)
  } catch {
    text = String(value)
  }
  if (typeof text !== 'string') text = String(text)
  return [
    {
      type: 'text',
      text: text.length > RESULT_RENDER_LIMIT ? `${text.slice(0, RESULT_RENDER_LIMIT)}…(truncated)` : text,
    },
  ]
}

const OUTPUT = {
  schema: { type: 'object', additionalProperties: true },
  render: (_args, value) => renderValue(value),
}

function tool(name, command, description, properties, required) {
  return {
    name,
    command,
    description,
    parameters: schema(properties, required ?? []),
    output: OUTPUT,
  }
}

const VM_ID = { type: 'string', description: 'VM identifier returned by vm_create or vm_list.' }

const TOOLS = [
  tool(
    'vm_create',
    ['vm', 'create'],
    'Create a virtual machine. Sandboxes are disposable and must carry an expiry; persistent '
      + 'VMs stay until deleted. A preset image is consumed through a writable child disk.',
    {
      name: { type: 'string', maxLength: 64 },
      preset: { type: 'string', description: 'Preset id as `namespace:name`.' },
      disposition: {
        type: 'string',
        enum: ['sandbox', 'persistent'],
        description: 'sandbox = discarded at expire_at (default persistent).',
      },
      expire_at: {
        type: 'string',
        description: 'Required for sandbox VMs: ISO-8601 UTC or a relative duration such as +2h.',
      },
      cpu: { type: 'integer', minimum: 1 },
      mem: { type: 'integer', minimum: 128, description: 'Memory in MiB.' },
      disk: { type: 'integer', minimum: 1, description: 'Disk size in GiB.' },
      iso: { type: 'string' },
      net: { type: 'string', enum: ['nat', 'none'] },
      tags: { type: 'array', items: { type: 'string' } },
      backend: { type: 'string', description: "Override this session's default backend for this VM." },
      start: { type: 'boolean', description: 'Start the VM right after creating it.' },
      extra: {
        type: 'object',
        additionalProperties: { type: ['string', 'number', 'boolean'] },
        description: 'Backend-specific key/value options, for example '
          + '{"guest_os":"windows11-64","vhv":true} for VMware, '
          + '{"ostype":"Ubuntu_64"} for VirtualBox, {"gen2":true,"switch":"Default Switch"} '
          + 'for Hyper-V, or {"node":"pve1","storage":"local-lvm","ostype":"win11"} for PVE.',
      },
    },
    ['name', 'disposition'],
  ),
  tool(
    'vm_list',
    ['vm', 'list'],
    'List the virtual machines visible to this session. Other sessions\' VMs stay hidden unless '
      + 'their owner granted access.',
    {
      owner: { type: 'string', description: '`mine` (default), `all`, or a session id.' },
      state: { type: 'string' },
      backend: { type: 'string', description: 'Only machines using this backend.' },
      disposition: { type: 'string', enum: ['sandbox', 'persistent'] },
      tag: { type: 'string' },
      text: { type: 'string', description: 'Case-insensitive match on name, tags and config.' },
      preset: { type: 'string' },
      limit: { type: 'integer', minimum: 1 },
      order: {
        type: 'string',
        enum: ['created_desc', 'created_asc', 'name', 'updated_desc'],
      },
    },
  ),
  tool(
    'vm_get',
    ['vm', 'get'],
    'Fetch one VM with its live state, sandbox countdown, capabilities and recent audit entries.',
    { id: VM_ID },
    ['id'],
  ),
  tool('vm_start', ['vm', 'start'], 'Start a stopped VM. Refused for an expired sandbox.',
    { id: VM_ID }, ['id']),
  tool('vm_stop', ['vm', 'stop'], 'Stop a VM immediately (power off).',
    { id: VM_ID, force: { type: 'boolean' } }, ['id']),
  tool('vm_shutdown', ['vm', 'shutdown'], 'Ask the guest to shut down gracefully.',
    { id: VM_ID }, ['id']),
  tool('vm_delete', ['vm', 'delete'],
    'Delete a VM and its child disk. Sandboxes are deleted without waiting for expiry.',
    { id: VM_ID, purge: { type: 'boolean', description: 'Also remove the disks.' } }, ['id']),
  tool('vm_configure', ['vm', 'configure'],
    'Change CPU, memory, disk size, name or tags of a stopped VM.',
    {
      id: VM_ID,
      cpu: { type: 'integer', minimum: 1 },
      mem: { type: 'integer', minimum: 128 },
      disk: { type: 'integer', minimum: 1 },
      name: { type: 'string', maxLength: 64 },
      tags: { type: 'array', items: { type: 'string' } },
    },
    ['id']),
  tool('vm_screen_capture', ['screen', 'capture'],
    'Capture the VM framebuffer as a PNG and return its path and dimensions.',
    {
      id: VM_ID,
      out: { type: 'string', description: 'Output path; defaults under the image store.' },
    },
    ['id']),
  tool('vm_input_send', ['input', 'send'],
    'Inject pointer, click, wheel, text, key or key-combo input into the VM.',
    {
      id: VM_ID,
      move: { type: 'string', description: 'Absolute position as `x,y`.' },
      click: { type: 'string', enum: ['left', 'middle', 'right'] },
      double_click: { type: 'boolean', description: 'Send a double click.' },
      wheel: { type: 'string', description: 'Scroll steps as `dx,dy`; negative scrolls down.' },
      text: { type: 'string', description: 'ASCII text to type.' },
      key: { type: 'string', description: 'Key name such as enter, esc, tab, left, f5.' },
      combo: { type: 'string', description: 'Chord such as ctrl+alt+del.' },
    },
    ['id']),
  tool('vm_connect_info', ['connect', 'info'],
    'Describe how a human would attach to this VM\'s console (RDP, VNC or noVNC).',
    { id: VM_ID }, ['id']),
  tool('vm_preset_query', ['preset', 'list'],
    'Query read-only preset disks by namespace, name, tag, OS, architecture, backend '
      + 'compatibility, size range or free text.',
    {
      ns: { type: 'string', description: 'Namespace filter.' },
      name: { type: 'string', description: 'Name substring.' },
      tag: { type: 'string' },
      os: { type: 'string' },
      arch: { type: 'string' },
      backend: { type: 'string', description: 'Only presets compatible with this backend.' },
      min_size: { type: 'integer', minimum: 0 },
      max_size: { type: 'integer', minimum: 0 },
      text: { type: 'string', description: 'Search title, summary, detail and tags.' },
      sort: {
        type: 'string',
        enum: ['created_desc', 'created_asc', 'name', 'size_asc', 'size_desc'],
      },
      limit: { type: 'integer', minimum: 1 },
    },
  ),
  tool('vm_preset_get', ['preset', 'get'],
    'Fetch one preset\'s full metadata and its reference count.',
    { id: { type: 'string', description: 'Preset id as `namespace:name`.' } }, ['id']),
  tool('vm_preset_register', ['preset', 'register'],
    'Register a read-only preset disk: import an image file, or seal an existing VM into one. '
      + 'Requires title, summary and detail so the preset is discoverable.',
    {
      id: { type: 'string', description: '`namespace:name`, segments [A-Za-z0-9._-].' },
      title: { type: 'string', maxLength: 120 },
      summary: { type: 'string', maxLength: 200, description: 'One line shown in lists.' },
      detail: {
        type: 'string',
        description: 'What the image contains, how to log in, what it is for.',
      },
      file: { type: 'string', description: 'Image file to import.' },
      from_vm: { type: 'string', description: 'Seal this VM instead of importing a file.' },
      confirm: {
        type: 'boolean',
        description: 'Required with from_vm: sealing stops the VM.',
      },
      os: { type: 'string' },
      arch: { type: 'string' },
      format: { type: 'string' },
      version: { type: 'string' },
      tags: { type: 'array', items: { type: 'string' } },
      compat: { type: 'array', items: { type: 'string' }, description: 'Compatible backends.' },
    },
    ['id', 'title', 'summary', 'detail']),
  tool('vm_preset_remove', ['preset', 'remove'],
    'Delete a preset and its image. Refused while a VM still references it.',
    { id: { type: 'string' }, confirm: { type: 'boolean', description: 'Acknowledge the deletion.' } },
    ['id', 'confirm']),
  tool('vm_backend_use', ['backend', 'use'],
    'Choose the default backend for subsequent operations in this session, or clear '
      + 'the session override to follow the global default. A single operation or VM can '
      + 'still select another backend explicitly (for example vm_create.backend).',
    {
      backend: { type: 'string', description: 'Backend id to use for this session.' },
      clear: {
        type: 'boolean',
        description: "Drop this session's override and follow the global default.",
      },
    }),
  tool('vm_backend_status', ['backend', 'status'],
    "Report this session's effective backend (or the requested one), its availability, "
      + 'capability matrix, required privileges and selection source.',
    { backend: { type: 'string', description: 'Inspect this backend instead.' } }),
  tool('vm_backend_operations', ['backend', 'operations'],
    'List the extra operations a backend extension provides (for example a backend-specific '
      + 'command); built-in backends keep their normal machine commands.',
    { backend: { type: 'string', description: 'Backend id to inspect.' } }),
  tool('vm_backend_call', ['backend', 'call'],
    'Run an operation that a backend extension defines. Call vm_backend_operations first to '
      + 'see the available names and their argument schema.',
    {
      backend: { type: 'string', description: 'Backend id; defaults to the session backend.' },
      operation: { type: 'string', description: 'Operation name from vm_backend_operations.' },
      args: { type: 'object', description: 'Arguments for the operation (default empty object).' },
    },
    ['operation']),
  // Cross-session access is granted by the owning session's user, never by the
  // caller, so this tool reports the command the user has to confirm instead of
  // touching the store.
  tool('vm_auth_request', null,
    'Ask the owning session\'s user to let this session use one of their VMs. The kernel '
      + 'never grants access on its own: it returns the command the user must confirm.',
    {
      to: { type: 'string', description: 'Session that should receive access.' },
      vm: { type: 'string', description: 'One VM id.' },
      all: { type: 'boolean', description: 'Ask for every VM of the owning session.' },
      until: { type: 'string', description: 'ISO-8601 UTC instant or +2h.' },
    },
    ['to']),
  tool('vm_audit_list', ['audit', 'list'],
    'Read the operation audit trail, including each call\'s purpose and privilege path.',
    {
      session: { type: 'string' },
      vm_id: { type: 'string' },
      limit: { type: 'integer', minimum: 1, maximum: 500 },
    }),
  tool('vm_privilege_status', ['privilege', 'status'],
    'Report the current token level and, per backend, whether the required privilege is '
      + 'satisfied plus the elevation routes available.',
    {}),
  tool('vm_privilege_elevate', ['privilege', 'elevate'],
    'Re-run a refused operation (identified by the one-shot op_ref from a '
      + 'PERMISSION_INSUFFICIENT error) under an elevated token. `delegate` routes the replay '
      + 'through the harness shell, which the execution-privilege selector can elevate.',
    {
      mode: { type: 'string', enum: ['uac-self', 'delegate'] },
      op_ref: { type: 'string', description: 'One-shot reference from the error.' },
    },
    ['mode', 'op_ref']),
]

const TOOL_BY_NAME = new Map(TOOLS.map(entry => [entry.name, entry]))

// ---------------------------------------------------------------------------
// Projection: recent VM activity of this session (what the UI badges read)
// ---------------------------------------------------------------------------

function isActivityRecord(value) {
  return (
    isRecord(value)
    && typeof value.callId === 'string'
    && typeof value.tool === 'string'
    && (value.status === 'running' || value.status === 'ok' || value.status === 'failed')
  )
}

const stateSchema = {
  parse(value) {
    if (!isRecord(value) || !Array.isArray(value.activity)) {
      throw new Error('vmBridge state must be { activity: Activity[] }')
    }
    if (!value.activity.every(isActivityRecord)) {
      throw new Error('vmBridge activity entries need callId, tool and status')
    }
    return value
  },
}

function applyEvent(state, event) {
  if (!isRecord(event) || !isRecord(event.data)) return state
  const data = event.data

  if (event.type === 'tool/call') {
    const name = data.name
    if (typeof name !== 'string' || !name.startsWith('vm_')) return state
    const callId = data.callId
    if (typeof callId !== 'string' || callId === '') return state
    let args = {}
    try {
      args = typeof data.arguments === 'string' ? JSON.parse(data.arguments) : {}
    } catch {
      args = {}
    }
    const purpose = typeof args?.purpose === 'string' ? args.purpose.slice(0, PURPOSE_MAX) : ''
    const entry = {
      callId,
      tool: name,
      purpose,
      status: 'running',
      at: typeof event.time === 'number' ? event.time : Date.now(),
    }
    const activity = [entry, ...state.activity.filter(item => item.callId !== callId)]
    return { activity: activity.slice(0, ACTIVITY_LIMIT) }
  }

  if (event.type === 'tool/result') {
    const message = isRecord(data.message) ? data.message : undefined
    const callId = message?.toolCallId
    if (typeof callId !== 'string') return state
    const index = state.activity.findIndex(item => item.callId === callId)
    if (index < 0) return state
    const entry = state.activity[index]
    if (entry.status !== 'running') return state
    const failed = message?.isError === true || data.isError === true
    const updated = { ...entry, status: failed ? 'failed' : 'ok' }
    const activity = [...state.activity]
    activity[index] = updated
    return { activity }
  }

  if (event.type === 'turn/end') {
    // A cancelled call can settle without its own result; do not leave it running.
    if (!state.activity.some(item => item.status === 'running')) return state
    return { activity: state.activity.map(item => (item.status === 'running' ? { ...item, status: 'failed' } : item)) }
  }

  return state
}

// ---------------------------------------------------------------------------
// Virtual pointer feedback
//
// Borrowed from DSH's Computer Use animations: the feedback pointer is only a
// visual hint, never an input device. One VM preview (like one CUA window) has
// one pointer, and Session ids are owners that keep that pointer visible until
// their turn ends or the 30 s stay expires. This preserves DSH's multi-session
// visibility semantics without pretending the guest has multiple OS pointers.
// ---------------------------------------------------------------------------

function pointerGestureFromResult(result) {
  if (!isRecord(result) || !Array.isArray(result.events)) return null
  for (let index = result.events.length - 1; index >= 0; index -= 1) {
    const event = result.events[index]
    if (!isRecord(event) || !Number.isFinite(event.x) || !Number.isFinite(event.y)) continue
    if (event.kind === 'move') {
      return { x: event.x, y: event.y, gesture: { kind: 'move' } }
    }
    if (event.kind === 'click') {
      return {
        x: event.x,
        y: event.y,
        gesture: { kind: 'click', count: event.double === true ? 2 : 1 },
      }
    }
    if (event.kind === 'wheel') {
      return {
        x: event.x,
        y: event.y,
        gesture: {
          kind: 'wheel',
          dx: Number.isFinite(event.dx) ? event.dx : 0,
          dy: Number.isFinite(event.dy) ? event.dy : 0,
        },
      }
    }
  }
  return null
}

function recordPointerFeedback(board, owner, vmId, result, now = Date.now()) {
  if (!(board instanceof Map) || typeof owner !== 'string' || owner === ''
      || typeof vmId !== 'string' || vmId === '') return null
  const next = pointerGestureFromResult(result)
  if (next === null) return null
  const entry = board.get(vmId) ?? {
    x: 0,
    y: 0,
    gesture: { kind: 'move' },
    owners: new Map(),
    updatedAt: 0,
  }
  entry.x = next.x
  entry.y = next.y
  entry.gesture = next.gesture
  entry.updatedAt = now
  entry.owners.set(owner, now + POINTER_STAY_MS)
  board.set(vmId, entry)
  return entry
}

function prunePointerFeedback(board, now = Date.now()) {
  const changed = []
  if (!(board instanceof Map)) return changed
  for (const [vmId, entry] of board) {
    let removed = false
    for (const [owner, expiresAt] of entry.owners) {
      if (expiresAt <= now) {
        entry.owners.delete(owner)
        removed = true
      }
    }
    if (entry.owners.size === 0) {
      board.delete(vmId)
      changed.push(vmId)
    } else if (removed) {
      changed.push(vmId)
    }
  }
  return changed
}

function clearPointerFeedbackOwner(board, owner, now = Date.now()) {
  const changed = []
  if (!(board instanceof Map) || typeof owner !== 'string' || owner === '') return changed
  prunePointerFeedback(board, now)
  for (const [vmId, entry] of board) {
    if (!entry.owners.delete(owner)) continue
    changed.push(vmId)
    if (entry.owners.size === 0) board.delete(vmId)
  }
  return changed
}

function pointerFeedbackView(vmId, entry) {
  const deadlines = [...entry.owners.values()]
  return {
    vm_id: vmId,
    x: entry.x,
    y: entry.y,
    gesture: entry.gesture,
    updated_at: entry.updatedAt,
    expires_at: deadlines.length === 0 ? 0 : Math.max(...deadlines),
  }
}

function listPointerFeedback(board, now = Date.now(), allowedVmIds) {
  prunePointerFeedback(board, now)
  if (!(board instanceof Map)) return []
  const allowed = allowedVmIds instanceof Set ? allowedVmIds : null
  const out = []
  for (const [vmId, entry] of board) {
    if (allowed !== null && !allowed.has(vmId)) continue
    out.push(pointerFeedbackView(vmId, entry))
  }
  out.sort((a, b) => String(a.vm_id).localeCompare(String(b.vm_id)))
  return out
}

function pointerFeedbackForVm(board, vmId, now = Date.now()) {
  return listPointerFeedback(board, now, new Set([vmId]))[0] ?? null
}

// ---------------------------------------------------------------------------
// Host entry
// ---------------------------------------------------------------------------

export function apply(ctx, config = {}) {
  const kernelPath = resolveKernelPath(config)
  const configDir = typeof config.configDir === 'string' ? config.configDir.trim() : ''
  const httpRoutes = config.httpRoutes !== false
  const janitorIntervalMs =
    typeof config.janitorIntervalMs === 'number' ? config.janitorIntervalMs : JANITOR_DEFAULT_MS

  const baseOptions = { configDir, timeoutMs: DEFAULT_TIMEOUT_MS }
  const pointerFeedback = new Map()
  const pointerClients = new Map()

  function broadcastPointer(vmId) {
    const clients = pointerClients.get(vmId)
    if (!clients || clients.size === 0) return
    const pointer = pointerFeedbackForVm(pointerFeedback, vmId)
    for (const client of clients) {
      try {
        client.send({ ok: true, type: 'pointer', vm: vmId, pointer })
      } catch {
        // A closed socket is removed by its own close listener.
      }
    }
  }

  function clearPointerOwners(owner) {
    const changed = clearPointerFeedbackOwner(pointerFeedback, owner)
    for (const vmId of changed) broadcastPointer(vmId)
  }

  // Mandatory sandbox-first policy. This is deliberately unconditional: there
  // is no config switch and no per-session filter. The global section becomes
  // part of every Agent's assembled system prompt. It stays active if the VM
  // tools are later restricted, because the instruction must outlive any one
  // tool registration. `complete` is intentionally not set: this is a policy
  // section, not a replacement for the rest of the system prompt.
  ctx.effect(
    () =>
      ctx.systemPrompt.section({
        name: SYSTEM_PROMPT_NAME,
        order: SYSTEM_PROMPT_ORDER,
        text: SYSTEM_PROMPT_TEXT,
        interpolate: false,
        retirement: 'VM bridge 的沙箱与虚拟机优先指令不再生效。',
      }),
    'vm-bridge: mandatory sandbox-first system prompt',
  )

  function kernelFor(session, tokens, options = {}) {
    if (kernelPath === undefined) {
      throw new KernelError({
        code: 'KERNEL_UNAVAILABLE',
        message:
          'vmbridge.exe was not found. Build kernel/ or set `kernelPath` in the vm-bridge row '
          + 'config.',
      })
    }
    return spawnKernel(kernelPath, tokens, { ...baseOptions, ...options, session })
  }

  async function call(session, tokens, options) {
    const envelope = await kernelFor(session, tokens, options)
    if (envelope.ok !== true) throw new KernelError(envelope.error ?? { code: 'KERNEL_ERROR' })
    return envelope.data
  }

  function sessionOf(exec) {
    const session = exec?.agent?.session?.id
    if (typeof session !== 'string' || session === '') {
      throw new Error('vm-bridge: this tool needs the calling agent\'s own session')
    }
    return session
  }

  // ---- tools ------------------------------------------------------------
  const CUSTOM_EXECUTORS = {
    vm_privilege_elevate: async (args, exec) => {
      requirePurpose(args)
      const session = sessionOf(exec)
      return elevate(args, session)
    },
    vm_auth_request: async (args, exec) => {
      requirePurpose(args)
      sessionOf(exec)
      const to = typeof args.to === 'string' ? args.to.trim() : ''
      const vm = typeof args.vm === 'string' ? args.vm.trim() : ''
      if (to === '') throw new Error('vm-bridge: `to` is required (the session to grant)')
      if (vm === '' && args.all !== true) {
        throw new Error('vm-bridge: pass `vm` for one machine or `all: true` for every VM')
      }
      const scope = vm === '' ? '--all' : `--vm ${vm}`
      const until = typeof args.until === 'string' && args.until !== '' ? ` --until ${args.until}` : ''
      return {
        status: 'requires_user_action',
        grantee_session: to,
        vm: vm === '' ? null : vm,
        scope: vm === '' ? 'all' : 'vm',
        command: `vmbridge auth grant --to ${to} ${scope}${until} --yes`,
        note:
          'Run that command in the owning session (or approve the confirmation card in the '
          + 'VM panel). A session cannot widen its own visibility.',
      }
    },
  }

  for (const entry of TOOLS) {
    const execute =
      CUSTOM_EXECUTORS[entry.name] ??
      (async (args, exec) => {
        requirePurpose(args)
        const session = sessionOf(exec)
        const tokens = [...entry.command, ...paramsToArgv(args)]
        const result = await call(session, tokens)
        if (entry.name === 'vm_input_send') {
          const vmId = typeof args.id === 'string' ? args.id : ''
          if (recordPointerFeedback(pointerFeedback, session, vmId, result)) {
            broadcastPointer(vmId)
          }
        }
        return result
      })

    ctx.effect(
      () =>
        ctx.tools.register({
          name: entry.name,
          description: entry.description,
          parameters: entry.parameters,
          output: entry.output,
          execute,
        }),
      `vm-bridge: ${entry.name} tool`,
    )
  }

  // ---- delegate elevation ----------------------------------------------
  function toShellCommand(tokens) {
    return (
      '& ' +
      tokens
        .map(token => `'${String(token).replaceAll("'", "''")}'`)
        .join(' ')
    )
  }

  async function runViaShell(commandLine) {
    const shell = ctx.get('shell')
    if (shell === undefined || shell === null) {
      throw new KernelError({
        code: 'DELEGATE_UNAVAILABLE',
        message:
          'No shell executor is mounted, so the delegate elevation route is unavailable. '
          + 'Use mode `uac-self` instead.',
      })
    }
    const execution = await shell.execute(shell.resolve({ command: commandLine }))
    const result = await execution.result()
    return {
      code: result.exitCode,
      stdout: result.stdout?.text ?? '',
      stderr: result.stderr?.text ?? '',
    }
  }

  async function elevate(args, session) {
    const ref = typeof args.op_ref === 'string' ? args.op_ref : ''
    if (ref === '') throw new Error('vm-bridge: `op_ref` is required')
    const mode = args.mode === 'delegate' ? 'delegate' : 'uac-self'

    if (mode === 'uac-self') {
      return call(session, ['privilege', 'elevate', '--mode', 'uac-self', '--op-ref', ref])
    }

    // The disjunctive route: the kernel reports the exact command line it stored,
    // this row replays it through the harness shell (elevated by the execution
    // privilege selector), then consumes the reference.
    const stored = await call(session, ['privilege', 'show', '--op-ref', ref])
    const argv = Array.isArray(stored?.argv) ? stored.argv : []
    if (argv.length === 0) {
      throw new KernelError({
        code: 'ELEVATION_FAILED',
        message: 'the stored elevation request has no command line',
        op_ref: ref,
      })
    }
    if (kernelPath === undefined) {
      throw new KernelError({ code: 'KERNEL_UNAVAILABLE', message: 'vmbridge.exe was not found' })
    }

    const tokens = [kernelPath, ...argv, '--json', '--session', stored.session ?? session]
    if (configDir !== '') tokens.push('--config-dir', configDir)
    const run = await runViaShell(toShellCommand(tokens))
    const envelope = parseEnvelope(run.stdout)

    await kernelFor(session, ['privilege', 'consume', '--op-ref', ref])

    if (envelope === undefined) {
      throw new KernelError({
        code: 'ELEVATION_FAILED',
        message: run.stderr.trim() || `the delegated run printed no envelope (exit ${run.code})`,
        op_ref: ref,
        mode,
      })
    }
    if (envelope.ok !== true) {
      throw new KernelError({ ...(envelope.error ?? { code: 'ELEVATION_FAILED' }), op_ref: ref })
    }
    return envelope.data
  }

  // ---- projection ------------------------------------------------------
  ctx.effect(
    () =>
      ctx.sessionProjections.register({
        key: PROJECTION_KEY,
        stateVersion: PROJECTION_VERSION,
        stateSchema,
        init: () => ({ activity: [] }),
        apply: applyEvent,
        wire: { viewSchema: stateSchema, view: state => state },
      }),
    'vm-bridge: session projection',
  )

  if (typeof ctx.on === 'function') {
    ctx.on('session/event', (session, event) => {
      if (event?.type === 'turn/end' && typeof session?.id === 'string') {
        clearPointerOwners(session.id)
      }
    })
    ctx.on('agent/disposed', info => {
      if (typeof info?.agent?.id === 'string') clearPointerOwners(info.agent.id)
    })
  }

  // ---- commands --------------------------------------------------------
  // Command names are bare (`vm`, not `/vm`): the loader validates them against
  // /^[a-z][a-z0-9_-]*$/ and the UI adds the slash.
  const commandText = {
    vm: 'The "Virtual machines" panel lives in the left sidebar: open it to see VMs, preset disks, backend settings, grants and the audit trail.',
    'vm-backend': 'Backend settings live in the "Virtual machines" panel (left sidebar) on the Backend tab.',
    'vm-grant': 'Cross-session grants live in the "Virtual machines" panel (left sidebar) on the Grants tab.',
  }
  for (const [name, text] of Object.entries(commandText)) {
    ctx.effect(
      () =>
        ctx.commands.register({
          name,
          definitionId: `@local/dsh-vm-bridge#${name}`,
          description: text,
          handler: () => ({ kind: 'success', text }),
        }),
      `vm-bridge: /${name} command`,
    )
  }

  // ---- browser routes --------------------------------------------------
  if (httpRoutes) {
    ctx.inject(['webServer', 'connection'], scope => {
      const rejectUnauthorized = (request, response) => {
        const connection = ctx.get('connection')
        const rejection = connection?.requestRejection?.(request)
        if (rejection === undefined || rejection === null) return false
        response.statusCode = rejection
        response.setHeader('content-type', 'text/plain; charset=utf-8')
        response.setHeader('cache-control', 'no-store')
        response.end('vm-bridge: authenticated browser session required\n')
        return true
      }

      const sendJson = (response, statusCode, body) => {
        response.statusCode = statusCode
        response.setHeader('content-type', 'application/json; charset=utf-8')
        response.setHeader('cache-control', 'no-store')
        response.end(JSON.stringify(body))
      }

      const queryOf = request => {
        try {
          return new URL(request.url ?? '/', 'http://127.0.0.1').searchParams
        } catch {
          return new URLSearchParams()
        }
      }

      // GET /vm-bridge/state?session=<id>
      // The browser is the user: it may see every VM, so the query runs with
      // `--owner all` and reports each VM's owning session.
      scope.effect(
        () =>
          scope.webServer.register({
            kind: 'exact',
            path: '/vm-bridge/state',
            handler: async (request, response) => {
              if (rejectUnauthorized(request, response)) return
              const params = queryOf(request)
              const session = params.get('session') ?? ''
              const compact = params.get('compact') === '1'
              try {
                // `--as-user` marks the caller as the authenticated human at the
                // console, so the panel can list every session's VMs and every
                // grant. The cookie check above is what makes that safe.
                const status = await call(session, ['status', '--as-user'])
                let vms = null
                let presets = null
                let grants = null
                let audit = null
                if (!compact) {
                  vms = await call(session, [
                    'vm',
                    'list',
                    '--owner',
                    'all',
                    '--limit',
                    '200',
                    '--as-user',
                  ])
                  presets = await call(session, ['preset', 'list', '--limit', '200'])
                  grants = await call(session, ['auth', 'list', '--all', '--as-user'])
                  // The management panel shows the console-wide audit trail. Passing
                  // the panel's viewer session here would filter the kernel query to
                  // that synthetic id and hide every agent's records.
                  audit = await call('', ['audit', 'list', '--limit', '40', '--as-user'])
                }
                // The same query without `--as-user` is what this specific
                // Session may see: its own VMs plus those explicitly shared
                // with it. Session-scoped GUIs use this list, never the
                // console-wide inventory above.
                const scoped = await call(session, [
                  'vm',
                  'list',
                  '--owner',
                  'all',
                  '--limit',
                  '200',
                ])
                const backends = await call(session, ['backend', 'list'])
                const visibleVms = compact ? [] : (vms?.vms ?? [])
                const sessionVms = Array.isArray(scoped?.vms) ? scoped.vms : []
                const allowedVmIds = new Set(
                  [...visibleVms, ...sessionVms]
                    .map(vm => vm?.id)
                    .filter(id => typeof id === 'string'),
                )
                const pointer_feedback = listPointerFeedback(
                  pointerFeedback,
                  Date.now(),
                  allowedVmIds,
                )
                sendJson(response, 200, {
                  ok: true,
                  data: {
                    session,
                    backend: status?.active_backend ?? null,
                    backend_source: status?.active_backend_source ?? null,
                    global_backend: status?.global_backend ?? backends?.global ?? null,
                    session_backend: status?.session_backend ?? backends?.session_backend ?? null,
                    sandbox_only: status?.sandbox_only === true,
                    token: status?.token ?? null,
                    vm_counts: status?.vm_counts ?? null,
                    vms: visibleVms,
                    session_vms: sessionVms,
                    pointer_feedback,
                    presets: presets?.presets ?? [],
                    grants: grants?.grants ?? [],
                    audit: audit?.records ?? [],
                    backends: backends?.backends ?? [],
                  },
                })
              } catch (error) {
                sendJson(response, 200, {
                  ok: false,
                  error: error?.payload ?? { code: 'KERNEL_ERROR', message: String(error) },
                })
              }
            },
          }),
        'vm-bridge: state route',
      )

      // GET /vm-bridge/screenshot?vm=<id>&session=<owner>
      scope.effect(
        () =>
          scope.webServer.register({
            kind: 'exact',
            path: '/vm-bridge/screenshot',
            handler: async (request, response) => {
              if (rejectUnauthorized(request, response)) return
              const params = queryOf(request)
              const vmId = params.get('vm') ?? ''
              const owner = params.get('session') ?? ''
              if (vmId === '') {
                sendJson(response, 400, { ok: false, error: { code: 'INVALID_ARGUMENT' } })
                return
              }
              try {
                const capture = await call(
                  owner,
                  ['screen', 'capture', '--id', vmId, '--purpose', 'management UI preview'],
                  { timeoutMs: 60_000 },
                )
                const file = capture?.path
                if (typeof file !== 'string' || !fs.existsSync(file)) {
                  throw new Error('capture produced no readable file')
                }
                const bytes = fs.readFileSync(file)
                response.statusCode = 200
                response.setHeader('content-type', 'image/png')
                response.setHeader('cache-control', 'no-store')
                response.end(bytes)
              } catch (error) {
                sendJson(response, 200, {
                  ok: false,
                  error: error?.payload ?? { code: 'CAPTURE_FAILED', message: String(error) },
                })
              }
            },
          }),
        'vm-bridge: screenshot route',
      )

      // GET (Upgrade: websocket) /vm-bridge/screenshot/stream?vm=<id>&session=<owner>
      // Pushes PNG frames over a real RFC 6455 WebSocket. Authentication uses the
      // same browser-session rejection as the HTTP routes. The kernel still owns
      // capture and authorization; this route only transports frames.
      scope.effect(
        () =>
          scope.webServer.registerUpgrade({
            path: '/vm-bridge/screenshot/stream',
            handler: (request, socket, head) => {
              const rejection = ctx.get('connection')?.requestRejection?.(request)
              if (rejection !== undefined && rejection !== null) {
                socket.write(
                  `HTTP/1.1 ${rejection} ${rejection === 403 ? 'Forbidden' : 'Unauthorized'}\r\n`
                  + 'Connection: close\r\nCache-Control: no-store\r\n\r\n',
                )
                socket.destroy()
                return
              }
              const params = queryOf(request)
              const vmId = params.get('vm') ?? ''
              const owner = params.get('session') ?? ''
              if (vmId === '') {
                socket.write('HTTP/1.1 400 Bad Request\r\nConnection: close\r\n\r\n')
                socket.destroy()
                return
              }
              const tempFile = path.join(
                os.tmpdir(),
                `vmbridge-live-${process.pid}-${Date.now()}-${Math.random().toString(16).slice(2)}.png`,
              )
              const handle = startScreenshotStream({
                req: request,
                socket,
                head,
                capture: async () => {
                  const capture = await call(
                    owner,
                    [
                      'screen',
                      'capture',
                      '--id',
                      vmId,
                      '--out',
                      tempFile,
                      '--purpose',
                      'management UI live preview',
                    ],
                    { timeoutMs: 60_000 },
                  )
                  const file = capture?.path
                  if (typeof file !== 'string' || !fs.existsSync(file)) {
                    throw new Error('capture produced no readable file')
                  }
                  return {
                    bytes: fs.readFileSync(file),
                    width: capture.width,
                    height: capture.height,
                  }
                },
                intervalMs: 700,
              })
              let clients = pointerClients.get(vmId)
              if (!clients) {
                clients = new Set()
                pointerClients.set(vmId, clients)
              }
              clients.add(handle)
              const initialPointer = pointerFeedbackForVm(pointerFeedback, vmId)
              if (initialPointer !== null) {
                try {
                  handle.send({ ok: true, type: 'pointer', vm: vmId, pointer: initialPointer })
                } catch {
                  // The capture pump will close a dead socket.
                }
              }
              socket.once('close', () => {
                handle.close()
                clients.delete(handle)
                if (clients.size === 0 && pointerClients.get(vmId) === clients) {
                  pointerClients.delete(vmId)
                }
                try {
                  fs.rmSync(tempFile, { force: true })
                } catch {
                  // the temp file is best-effort cleanup
                }
              })
            },
          }),
        'vm-bridge: screenshot stream upgrade route',
      )

      // POST /vm-bridge/backend/setup
      // Body: { backend, endpoint?, token?, node?, storage?, bridge?, insecure? }
      // The token is only forwarded to the kernel's `setup --token` flag (which
      // persists it through the kernel credential store). It is never returned,
      // logged or included in any error payload.
      scope.effect(
        () =>
          scope.webServer.register({
            kind: 'exact',
            path: '/vm-bridge/backend/setup',
            handler: async (request, response) => {
              if (rejectUnauthorized(request, response)) return
              if ((request.method ?? 'GET').toUpperCase() !== 'POST') {
                sendJson(response, 405, { ok: false, error: { code: 'METHOD_NOT_ALLOWED' } })
                return
              }
              const chunks = []
              let size = 0
              for await (const chunk of request) {
                const buffer = Buffer.isBuffer(chunk) ? chunk : Buffer.from(String(chunk))
                size += buffer.length
                if (size > SETUP_BODY_LIMIT) {
                  sendJson(response, 413, {
                    ok: false,
                    error: { code: 'PAYLOAD_TOO_LARGE', message: 'setup body is too large' },
                  })
                  return
                }
                chunks.push(buffer)
              }
              const raw = Buffer.concat(chunks).toString('utf8')
              let payload
              try {
                payload = JSON.parse(raw === '' ? '{}' : raw)
              } catch {
                sendJson(response, 400, {
                  ok: false,
                  error: { code: 'INVALID_ARGUMENT', message: 'setup body must be valid JSON' },
                })
                return
              }
              const parsed = parseSetupPayload(payload)
              if (!parsed.ok) {
                sendJson(response, 400, parsed)
                return
              }
              const secrets = typeof parsed.fields.token === 'string' ? [parsed.fields.token] : []
              try {
                const tokens = buildSetupTokens(parsed.backend, parsed.fields)
                const data = await call('', tokens, { redactCommand: true })
                sendJson(response, 200, { ok: true, data: scrubSetupValue(data, secrets) })
              } catch (error) {
                const rawError = error?.payload ?? { code: 'KERNEL_ERROR', message: String(error) }
                const cleaned = scrubSetupValue(rawError, secrets)
                sendJson(response, 200, {
                  ok: false,
                  error: isRecord(cleaned) && typeof cleaned.code === 'string'
                    ? cleaned
                    : { code: 'KERNEL_ERROR', message: String(cleaned?.message ?? 'setup failed') },
                })
              }
            },
          }),
        'vm-bridge: backend setup route',
      )

      // POST /vm-bridge/backend/use  { session, backend?, clear? }
      // Session-level default backend selection. The global `setup` row keeps
      // changing the installation-wide default; this route only changes what
      // one Session uses for its subsequent operations.
      scope.effect(
        () =>
          scope.webServer.register({
            kind: 'exact',
            path: '/vm-bridge/backend/use',
            handler: async (request, response) => {
              if (rejectUnauthorized(request, response)) return
              if ((request.method ?? 'GET').toUpperCase() !== 'POST') {
                sendJson(response, 405, { ok: false, error: { code: 'METHOD_NOT_ALLOWED' } })
                return
              }
              const chunks = []
              let size = 0
              for await (const chunk of request) {
                const buffer = Buffer.isBuffer(chunk) ? chunk : Buffer.from(String(chunk))
                size += buffer.length
                if (size > SETUP_BODY_LIMIT) {
                  sendJson(response, 413, {
                    ok: false,
                    error: { code: 'PAYLOAD_TOO_LARGE', message: 'backend selection body is too large' },
                  })
                  return
                }
                chunks.push(buffer)
              }
              let payload
              try {
                const raw = Buffer.concat(chunks).toString('utf8')
                payload = JSON.parse(raw === '' ? '{}' : raw)
              } catch {
                sendJson(response, 400, {
                  ok: false,
                  error: { code: 'INVALID_ARGUMENT', message: 'backend selection body must be valid JSON' },
                })
                return
              }
              const parsed = parseBackendUsePayload(payload)
              if (!parsed.ok) {
                sendJson(response, 400, parsed)
                return
              }
              const tokens = parsed.clear
                ? ['backend', 'use', '--clear']
                : ['backend', 'use', '--backend', parsed.backend]
              try {
                const data = await call(parsed.session, tokens)
                sendJson(response, 200, { ok: true, data })
              } catch (error) {
                sendJson(response, 200, {
                  ok: false,
                  error: error?.payload ?? { code: 'KERNEL_ERROR', message: String(error) },
                })
              }
            },
          }),
        'vm-bridge: backend use route',
      )

      // POST /vm-bridge/action  { session, action, id, purpose }
      const ACTION_COMMANDS = {
        start: ['vm', 'start'],
        stop: ['vm', 'stop'],
        shutdown: ['vm', 'shutdown'],
        pause: ['vm', 'pause'],
        resume: ['vm', 'resume'],
        delete: ['vm', 'delete'],
        renew: ['vm', 'configure'],
      }
      scope.effect(
        () =>
          scope.webServer.register({
            kind: 'exact',
            path: '/vm-bridge/action',
            handler: async (request, response) => {
              if (rejectUnauthorized(request, response)) return
              if ((request.method ?? 'GET').toUpperCase() !== 'POST') {
                sendJson(response, 405, { ok: false, error: { code: 'METHOD_NOT_ALLOWED' } })
                return
              }
              let body = ''
              for await (const chunk of request) body += chunk
              let payload
              try {
                payload = JSON.parse(body === '' ? '{}' : body)
              } catch {
                sendJson(response, 400, { ok: false, error: { code: 'INVALID_ARGUMENT' } })
                return
              }
              const action = typeof payload.action === 'string' ? payload.action : ''
              const vmId = typeof payload.id === 'string' ? payload.id : ''
              const owner = typeof payload.session === 'string' ? payload.session : ''
              if (action === 'input') {
                const ownerId = normalizeSessionId(owner)
                if (vmId === '' || ownerId === undefined) {
                  sendJson(response, 400, {
                    ok: false,
                    error: { code: 'INVALID_ARGUMENT', message: 'session and id are required' },
                  })
                  return
                }
                const parsedInput = parseUiInput(payload.input)
                if (!parsedInput.ok) {
                  sendJson(response, 400, {
                    ok: false,
                    error: { code: 'INVALID_ARGUMENT', message: parsedInput.message },
                  })
                  return
                }
                const purpose = `management UI: input ${vmId}`.slice(0, PURPOSE_MAX)
                try {
                  const data = await call(ownerId, [
                    'input',
                    'send',
                    '--id',
                    vmId,
                    '--purpose',
                    purpose,
                    ...parsedInput.tokens,
                  ])
                  if (recordPointerFeedback(pointerFeedback, ownerId, vmId, data)) {
                    broadcastPointer(vmId)
                  }
                  sendJson(response, 200, { ok: true, data })
                } catch (error) {
                  sendJson(response, 200, {
                    ok: false,
                    error: error?.payload ?? { code: 'KERNEL_ERROR', message: String(error) },
                  })
                }
                return
              }
              const command = ACTION_COMMANDS[action]
              if (command === undefined || vmId === '') {
                sendJson(response, 400, {
                  ok: false,
                  error: { code: 'INVALID_ARGUMENT', message: 'action and id are required' },
                })
                return
              }
              const purpose = `management UI: ${action} ${vmId}`.slice(0, PURPOSE_MAX)
              try {
                const data = await call(owner, [...command, '--id', vmId, '--purpose', purpose])
                sendJson(response, 200, { ok: true, data })
              } catch (error) {
                sendJson(response, 200, {
                  ok: false,
                  error: error?.payload ?? { code: 'KERNEL_ERROR', message: String(error) },
                })
              }
            },
          }),
        'vm-bridge: action route',
      )
    })
  }

  // ---- sandbox janitor -------------------------------------------------
  if (janitorIntervalMs > 0) {
    ctx.effect(
      () =>
        ctx.timer.interval(() => {
          // Expiry cleanup is a system duty; failures must never surface as a plugin error.
          void kernelFor('', ['janitor']).catch(() => {})
        }, janitorIntervalMs),
      'vm-bridge: sandbox janitor',
    )
  }

  ctx.effect(
    () => () => {
      // Nothing long-lived to dispose: every kernel call is a short child process.
    },
    'vm-bridge: dispose',
  )
}

// Exported for the drift test: the harness tool table must match the kernel's
// MCP catalog.
export const __internals = {
  TOOLS,
  paramsToArgv,
  flagName,
  applyEvent,
  stateSchema,
  parseSetupPayload,
  buildSetupTokens,
  scrubSetupValue,
  normalizeSessionId,
  parseBackendUsePayload,
  parseUiInput,
  SYSTEM_PROMPT_NAME,
  SYSTEM_PROMPT_ORDER,
  SYSTEM_PROMPT_TEXT,
  POINTER_STAY_MS,
  pointerGestureFromResult,
  recordPointerFeedback,
  clearPointerFeedbackOwner,
  prunePointerFeedback,
  listPointerFeedback,
  pointerFeedbackForVm,
}
