<template>
  <section class="virtual-gamepad-section" v-if="supported || requestError">
    <div class="virtual-gamepad-section-heading">
      <div>
        <h3 class="h4 mb-1">{{ $t('troubleshooting.virtual_mic') }}</h3>
        <p class="mb-0">{{ $t('troubleshooting.virtual_mic_desc') }}</p>
      </div>
    </div>

    <div class="alert alert-info alert-inline" role="status" v-if="busy">
      <clock-3 :size="18" class="icon"></clock-3>
      {{ $t('troubleshooting.virtual_mic_waiting') }}
    </div>
    <div class="alert alert-success alert-inline" role="status" v-else-if="supported && state === 'ready'">
      <check-circle :size="18" class="icon"></check-circle>
      {{ $t('troubleshooting.virtual_mic_ready') }}
    </div>
    <div class="alert alert-warning alert-inline" role="alert" v-else-if="supported && state === 'installed_not_loaded'">
      <alert-triangle :size="18" class="icon"></alert-triangle>
      {{ lastError || $t('troubleshooting.virtual_mic_not_loaded') }}
    </div>
    <p v-else-if="supported" class="text-muted">{{ $t('troubleshooting.virtual_mic_not_installed') }}</p>

    <div class="alert alert-danger alert-inline" role="alert" v-if="errorMessage">
      <alert-circle :size="18" class="icon"></alert-circle>
      {{ errorMessage }}
    </div>

    <div class="d-flex flex-wrap gap-2">
      <button class="btn btn-primary" type="button" :disabled="busy" v-if="supported && state !== 'ready'" @click="run('install')">
        {{ $t(state === 'not_installed' ? 'troubleshooting.virtual_mic_install' : 'troubleshooting.virtual_mic_reinstall') }}
      </button>
      <button class="btn btn-outline-danger" type="button" :disabled="busy" v-if="supported && state !== 'not_installed'" @click="run('uninstall')">
        {{ $t('troubleshooting.virtual_mic_uninstall') }}
      </button>
    </div>
  </section>
</template>

<script>
  import { apiFetch } from './fetch_utils'
  import { AlertCircle, AlertTriangle, CheckCircle, Clock3 } from '@lucide/vue'

  const POLL_INTERVAL_MS = 1000;
  const MAX_POLL_FAILURES = 10;

  export default {
    components: { AlertCircle, AlertTriangle, CheckCircle, Clock3 },
    data() {
      return {
        supported: null,
        state: 'not_installed',
        job: 'idle',
        lastError: null,
        conflict: false,
        requestError: null,
        pollFailures: 0,
      };
    },
    computed: {
      busy() {
        return this.job !== 'idle';
      },
      errorMessage() {
        if (this.conflict) return this.$t('troubleshooting.virtual_mic_conflict');
        if (this.requestError) return this.requestError;
        // installed_not_loaded already shows last_error in its warning.
        return this.state === 'installed_not_loaded' ? null : this.lastError;
      },
    },
    mounted() {
      this.refresh();
    },
    beforeUnmount() {
      this._unmounted = true;
      this.stopPolling();
    },
    methods: {
      applyStatus(body) {
        if (this._unmounted) return;
        this.requestError = null;
        this.pollFailures = 0;
        this.supported = body.supported === true;
        if (!this.supported) return;
        this.state = body.state;
        this.job = body.job;
        this.lastError = body.last_error || null;
        if (this.busy) {
          this.schedulePoll();
        }
      },
      async readStatus(response) {
        const body = await response.json();
        if (!response.ok) throw Object.assign(new Error(body.error), { fromServer: Boolean(body.error) });
        return body;
      },
      async refresh() {
        try {
          const response = await apiFetch('/api/virtual-mic/status');
          this.applyStatus(await this.readStatus(response));
        } catch (err) {
          this.requestFailed(err, true);
        }
      },
      /**
       * Show a request failure and keep the last known state. A failing poll is retried until it
       * has failed too many times in a row, then the buttons are re-enabled.
       */
      requestFailed(err, polling = false) {
        console.error('Virtual microphone request failed:', err);
        if (this._unmounted) return;
        this.requestError = err.fromServer ? err.message : this.$t('troubleshooting.virtual_mic_unreachable');
        if (!polling || !this.busy) return;
        if (++this.pollFailures >= MAX_POLL_FAILURES) {
          this.job = 'idle';
        } else {
          this.schedulePoll();
        }
      },
      schedulePoll() {
        if (this._unmounted) return;
        this.stopPolling();
        this._pollTimer = setTimeout(() => this.refresh(), POLL_INTERVAL_MS);
      },
      stopPolling() {
        clearTimeout(this._pollTimer);
        this._pollTimer = null;
      },
      async run(action) {
        if (!window.confirm(this.$t('troubleshooting.virtual_mic_confirm'))) return;
        this.conflict = false;
        try {
          const response = await apiFetch(`/api/virtual-mic/${action}`, { method: 'POST' });
          if (response.status === 409) {
            this.conflict = true;
            await this.refresh();
            return;
          }
          this.applyStatus(await this.readStatus(response));
        } catch (err) {
          this.requestFailed(err);
        }
      },
    },
  };
</script>
