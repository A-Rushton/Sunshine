import { mount, flushPromises } from '@vue/test-utils'
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest'

import VirtualMicrophone from '../../src_assets/common/assets/web/VirtualMicrophone.vue'
import en from '../../src_assets/common/assets/web/public/assets/locale/en.json'

const t = key => key.split('.').reduce((node, part) => node?.[part], en) ?? key

const status = (state, job = 'idle', last_error = null) => ({ supported: true, state, job, last_error })

function jsonResponse(body, code = 200) {
  return { ok: code < 400, status: code, clone() { return this }, json: async () => body }
}

/**
 * @brief Mount the component against a queue of status responses; the last one repeats.
 */
async function mountMic(statuses, post = () => jsonResponse(status('not_installed', 'installing'), 202)) {
  const queue = [...statuses]
  const fetchMock = vi.fn(async (url, options) => {
    if (options?.method === 'POST') return post(url)
    return jsonResponse(queue.length > 1 ? queue.shift() : queue[0])
  })
  vi.stubGlobal('fetch', fetchMock)
  const wrapper = mount(VirtualMicrophone, { global: { mocks: { $t: t } } })
  await flushPromises()
  return { wrapper, fetchMock }
}

const posts = fetchMock => fetchMock.mock.calls.filter(([, options]) => options?.method === 'POST')
const buttons = wrapper => wrapper.findAll('button')

describe('VirtualMicrophone', () => {
  beforeEach(() => {
    vi.useFakeTimers()
  })

  afterEach(() => {
    vi.useRealTimers()
    vi.unstubAllGlobals()
    vi.restoreAllMocks()
  })

  it('renders nothing when unsupported', async () => {
    const { wrapper } = await mountMic([{ supported: false }])
    expect(wrapper.html()).toBe('<!--v-if-->')
  })

  it('renders the not installed state with an Install button', async () => {
    const { wrapper } = await mountMic([status('not_installed')])
    expect(wrapper.text()).toContain('Not installed')
    expect(buttons(wrapper).map(b => b.text())).toEqual(['Install'])
  })

  it('renders the installed but not loaded state with last_error', async () => {
    const { wrapper } = await mountMic([status('installed_not_loaded', 'idle', 'coreaudiod refused')])
    expect(wrapper.text()).toContain('coreaudiod refused')
    expect(buttons(wrapper).map(b => b.text())).toEqual(['Reinstall', 'Uninstall'])
  })

  it('renders a generic warning when no last_error is available', async () => {
    const { wrapper } = await mountMic([status('installed_not_loaded')])
    expect(wrapper.get('.alert-warning').text().length).toBeGreaterThan(0)
  })

  it('renders the ready state with an Uninstall button', async () => {
    const { wrapper } = await mountMic([status('ready')])
    expect(wrapper.text()).toContain('Installed — select "Sunshine Microphone" as the input in your apps')
    expect(buttons(wrapper).map(b => b.text())).toEqual(['Uninstall'])
  })

  it('renders last_error in an alert', async () => {
    const { wrapper } = await mountMic([status('not_installed', 'idle', 'User cancelled')])
    expect(wrapper.get('.alert-danger').text()).toContain('User cancelled')
  })

  it('confirms before installing and POSTs on accept', async () => {
    const confirm = vi.spyOn(window, 'confirm').mockReturnValue(true)
    const { wrapper, fetchMock } = await mountMic([status('not_installed')])
    await buttons(wrapper)[0].trigger('click')
    await flushPromises()
    expect(confirm).toHaveBeenCalledWith(en.troubleshooting.virtual_mic_confirm)
    expect(en.troubleshooting.virtual_mic_confirm).toContain('restarts macOS audio')
    const sent = posts(fetchMock)
    expect(sent).toHaveLength(1)
    expect(sent[0][0]).toBe('/api/virtual-mic/install')
  })

  it('uninstalls via the uninstall endpoint', async () => {
    vi.spyOn(window, 'confirm').mockReturnValue(true)
    const { wrapper, fetchMock } = await mountMic([status('ready')])
    await buttons(wrapper)[0].trigger('click')
    await flushPromises()
    expect(posts(fetchMock)[0][0]).toBe('/api/virtual-mic/uninstall')
  })

  it('sends nothing when the confirm is cancelled', async () => {
    vi.spyOn(window, 'confirm').mockReturnValue(false)
    const { wrapper, fetchMock } = await mountMic([status('not_installed')])
    await buttons(wrapper)[0].trigger('click')
    await flushPromises()
    expect(posts(fetchMock)).toHaveLength(0)
  })

  it('disables buttons, shows the waiting text and polls until idle', async () => {
    const { wrapper, fetchMock } = await mountMic([
      status('not_installed', 'installing'),
      status('not_installed', 'installing'),
      status('ready', 'idle'),
    ])
    expect(wrapper.text()).toContain('Waiting for administrator approval on the host…')
    expect(buttons(wrapper).every(b => b.attributes('disabled') !== undefined)).toBe(true)

    await vi.advanceTimersByTimeAsync(1000)
    expect(wrapper.text()).toContain('Waiting for administrator approval on the host…')
    await vi.advanceTimersByTimeAsync(1000)
    expect(wrapper.text()).not.toContain('Waiting for administrator approval')
    expect(wrapper.text()).toContain('Installed')

    const calls = fetchMock.mock.calls.length
    await vi.advanceTimersByTimeAsync(5000)
    expect(fetchMock.mock.calls.length).toBe(calls)
  })

  it('stops polling when unmounted', async () => {
    const { wrapper, fetchMock } = await mountMic([status('not_installed', 'installing')])
    wrapper.unmount()
    const calls = fetchMock.mock.calls.length
    await vi.advanceTimersByTimeAsync(5000)
    expect(fetchMock.mock.calls.length).toBe(calls)
  })

  it('shows the already running message on 409', async () => {
    vi.spyOn(window, 'confirm').mockReturnValue(true)
    const { wrapper } = await mountMic([status('not_installed')], () => jsonResponse({ error: 'busy' }, 409))
    await buttons(wrapper)[0].trigger('click')
    await flushPromises()
    expect(wrapper.text()).toContain('Another install or uninstall is already running.')
  })
})
