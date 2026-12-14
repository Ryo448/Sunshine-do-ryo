<script setup>
import { computed, onMounted, ref } from 'vue'

const props = defineProps({
  platform: String,
  config: Object,
})

const RESOLUTION_PRESETS = [
  { value: '1280x720', label: '720p', dims: '1280×720' },
  { value: '1366x768', label: 'HD+', dims: '1366×768' },
  { value: '1600x900', label: '900p', dims: '1600×900' },
  { value: '1920x1080', label: '1080p', dims: '1920×1080' },
  { value: '2560x1080', label: 'UW', dims: '2560×1080' },
  { value: '2560x1440', label: '1440p', dims: '2560×1440' },
  { value: '3840x2160', label: '4K', dims: '3840×2160' },
]

const FPS_PRESETS = [30, 60, 90, 120, 144, 240]

const config = props.config

// Resolution UI state
const isCustomResolution = ref(false)
const selectedResPreset = ref('1920x1080')
const lastResPreset = ref('1920x1080')
const customWidth = ref('2370')
const customHeight = ref('1080')
const resolutionError = ref('')

// Refresh rate / FPS UI state
const isCustomFps = ref(false)
const selectedFpsPreset = ref('60')
const lastFpsPreset = ref('60')
const customFps = ref('60')
const fpsError = ref('')

function parseResolution(raw) {
  if (!raw || typeof raw !== 'string') return null
  const match = raw.trim().match(/^(\d+)\s*[xX]\s*(\d+)$/)
  if (!match) return null
  const w = Number.parseInt(match[1], 10)
  const h = Number.parseInt(match[2], 10)
  if (!Number.isFinite(w) || !Number.isFinite(h) || w < 320 || w > 15360 || h < 200 || h > 8640) {
    return null
  }
  return { w, h, normalized: `${w}x${h}` }
}

function parseFps(raw) {
  if (raw === undefined || raw === null) return null
  const text = String(raw).trim()
  if (!/^\d+(\.\d+)?$/.test(text)) return null
  const num = Number.parseFloat(text)
  const rounded = Math.round(num)
  if (!Number.isFinite(rounded) || rounded < 15 || rounded > 480) {
    return null
  }
  return { value: rounded, text: String(rounded) }
}

const followClientResolution = computed({
  get() {
    return config.dd_resolution_option !== 'manual'
  },
  set(follow) {
    if (follow) {
      config.dd_resolution_option = 'auto'
      resolutionError.value = ''
    } else {
      config.dd_resolution_option = 'manual'
      if (isCustomResolution.value) {
        applyCustomResolutionInputs()
      } else {
        const chosen = selectedResPreset.value || lastResPreset.value || '1920x1080'
        selectedResPreset.value = chosen
        config.dd_manual_resolution = chosen
      }
    }
  },
})

const followClientFps = computed({
  get() {
    return config.dd_refresh_rate_option !== 'manual'
  },
  set(follow) {
    if (follow) {
      config.dd_refresh_rate_option = 'auto'
      fpsError.value = ''
    } else {
      config.dd_refresh_rate_option = 'manual'
      if (isCustomFps.value) {
        applyCustomFpsInput()
      } else {
        const chosen = selectedFpsPreset.value || lastFpsPreset.value || '60'
        selectedFpsPreset.value = chosen
        config.dd_manual_refresh_rate = chosen
      }
    }
  },
})

const resolutionBadgeText = computed(() => {
  if (followClientResolution.value) {
    return null
  }
  const parsed = parseResolution(config.dd_manual_resolution)
  return parsed ? `${parsed.w}×${parsed.h}` : (config.dd_manual_resolution || '1920×1080')
})

const fpsBadgeText = computed(() => {
  if (followClientFps.value) {
    return null
  }
  const parsed = parseFps(config.dd_manual_refresh_rate)
  return parsed ? `${parsed.value} FPS` : '60 FPS'
})

function syncResolutionFromConfig() {
  const parsed = parseResolution(config.dd_manual_resolution)
  if (!parsed) {
    isCustomResolution.value = false
    selectedResPreset.value = lastResPreset.value || '1920x1080'
    resolutionError.value = ''
    return
  }

  const presetMatch = RESOLUTION_PRESETS.find((item) => item.value === parsed.normalized)
  if (presetMatch) {
    isCustomResolution.value = false
    selectedResPreset.value = presetMatch.value
    lastResPreset.value = presetMatch.value
  } else {
    isCustomResolution.value = true
    selectedResPreset.value = ''
    customWidth.value = String(parsed.w)
    customHeight.value = String(parsed.h)
  }
  resolutionError.value = ''
}

function syncFpsFromConfig() {
  const parsed = parseFps(config.dd_manual_refresh_rate)
  if (!parsed) {
    isCustomFps.value = false
    selectedFpsPreset.value = lastFpsPreset.value || '60'
    fpsError.value = ''
    return
  }

  if (FPS_PRESETS.includes(parsed.value)) {
    isCustomFps.value = false
    selectedFpsPreset.value = parsed.text
    lastFpsPreset.value = parsed.text
  } else {
    isCustomFps.value = true
    selectedFpsPreset.value = ''
    customFps.value = parsed.text
  }
  fpsError.value = ''
}

function selectResolutionPreset(presetValue) {
  isCustomResolution.value = false
  selectedResPreset.value = presetValue
  lastResPreset.value = presetValue
  resolutionError.value = ''
  config.dd_resolution_option = 'manual'
  config.dd_manual_resolution = presetValue
}

function applyCustomResolutionInputs() {
  isCustomResolution.value = true
  selectedResPreset.value = ''
  config.dd_resolution_option = 'manual'

  const wText = String(customWidth.value ?? '').trim()
  const hText = String(customHeight.value ?? '').trim()
  if (!/^\d+$/.test(wText) || !/^\d+$/.test(hText)) {
    resolutionError.value = 'range'
    return
  }
  const w = Number.parseInt(wText, 10)
  const h = Number.parseInt(hText, 10)
  if (w < 320 || w > 15360 || h < 200 || h > 8640) {
    resolutionError.value = 'range'
    return
  }
  resolutionError.value = ''
  config.dd_manual_resolution = `${w}x${h}`
}

function onCustomResolutionToggle(event) {
  const checked = event.target.checked
  if (checked) {
    applyCustomResolutionInputs()
  } else {
    const fallback = lastResPreset.value || '1920x1080'
    selectResolutionPreset(fallback)
  }
}

function selectFpsPreset(fpsVal) {
  const fpsStr = String(fpsVal)
  isCustomFps.value = false
  selectedFpsPreset.value = fpsStr
  lastFpsPreset.value = fpsStr
  fpsError.value = ''
  config.dd_refresh_rate_option = 'manual'
  config.dd_manual_refresh_rate = fpsStr
}

function applyCustomFpsInput() {
  isCustomFps.value = true
  selectedFpsPreset.value = ''
  config.dd_refresh_rate_option = 'manual'

  const parsed = parseFps(customFps.value)
  if (!parsed) {
    fpsError.value = 'range'
    return
  }
  fpsError.value = ''
  config.dd_manual_refresh_rate = parsed.text
}

function onCustomFpsToggle(event) {
  const checked = event.target.checked
  if (checked) {
    applyCustomFpsInput()
  } else {
    const fallback = lastFpsPreset.value || '60'
    selectFpsPreset(fallback)
  }
}

onMounted(() => {
  syncResolutionFromConfig()
  syncFpsFromConfig()
})
</script>

<template>
  <!-- Duo Session Resolution (Windows) -->
  <div v-if="platform === 'windows'" class="card mb-3 duo-display-card" id="dd_resolution_option">
    <div class="card-body">
      <div class="d-flex flex-wrap justify-content-between align-items-center gap-2 mb-2">
        <div>
          <h5 class="card-title mb-1">{{ $t('config.duo_resolution_title') }}</h5>
          <p class="card-subtitle text-muted small mb-0">{{ $t('config.duo_resolution_desc') }}</p>
        </div>
        <span class="badge rounded-pill" :class="followClientResolution ? 'text-bg-primary' : 'text-bg-success'">
          {{ followClientResolution ? $t('config.duo_badge_client') : `${resolutionBadgeText} (${$t('config.duo_badge_fixed_pc')})` }}
        </span>
      </div>

      <div class="form-check form-switch mt-3">
        <input
          class="form-check-input"
          type="checkbox"
          role="switch"
          id="duoFollowClientResolution"
          v-model="followClientResolution"
        />
        <label class="form-check-label fw-medium" for="duoFollowClientResolution">
          {{ $t('config.duo_accept_client_resolution') }}
        </label>
        <div class="form-text">{{ $t('config.duo_accept_client_resolution_desc') }}</div>
      </div>

      <div v-show="!followClientResolution" class="mt-3 pt-3 border-top" id="dd_manual_resolution">
        <div class="form-label fw-medium mb-2">{{ $t('config.duo_preset_resolutions') }}</div>
        <div class="d-flex flex-wrap gap-2 mb-3">
          <button
            v-for="preset in RESOLUTION_PRESETS"
            :key="preset.value"
            type="button"
            class="btn btn-sm duo-preset-chip"
            :class="!isCustomResolution && selectedResPreset === preset.value ? 'btn-primary' : 'btn-outline-secondary'"
            @click="selectResolutionPreset(preset.value)"
          >
            <span class="fw-semibold">{{ preset.label }}</span>
            <span class="ms-1 opacity-75">{{ preset.dims }}</span>
          </button>
        </div>

        <div class="p-3 rounded duo-custom-box" :class="{ 'duo-custom-box-active': isCustomResolution }">
          <div class="form-check mb-2">
            <input
              class="form-check-input"
              type="checkbox"
              id="duoCustomResolutionCheck"
              :checked="isCustomResolution"
              @change="onCustomResolutionToggle"
            />
            <label class="form-check-label fw-medium" for="duoCustomResolutionCheck">
              {{ $t('config.duo_custom_resolution') }}
            </label>
          </div>
          <div class="row g-2 align-items-end">
            <div class="col-6 col-sm-4">
              <label for="duoCustomWidth" class="form-label small mb-1">{{ $t('config.duo_width_px') }}</label>
              <input
                id="duoCustomWidth"
                type="number"
                min="320"
                max="15360"
                step="1"
                class="form-control form-control-sm"
                v-model="customWidth"
                @input="applyCustomResolutionInputs"
              />
            </div>
            <div class="col-auto pb-1 fw-bold text-muted">×</div>
            <div class="col-5 col-sm-4">
              <label for="duoCustomHeight" class="form-label small mb-1">{{ $t('config.duo_height_px') }}</label>
              <input
                id="duoCustomHeight"
                type="number"
                min="200"
                max="8640"
                step="1"
                class="form-control form-control-sm"
                v-model="customHeight"
                @input="applyCustomResolutionInputs"
              />
            </div>
          </div>
          <div v-if="resolutionError" class="text-danger small mt-2">
            {{ $t('config.duo_custom_resolution_invalid') }}
          </div>
          <div class="form-text mt-2">{{ $t('config.duo_fixed_resolution_hint') }}</div>
        </div>
      </div>
    </div>
  </div>

  <!-- Duo Session FPS / Refresh Rate (Windows) -->
  <div v-if="platform === 'windows'" class="card mb-3 duo-display-card" id="dd_refresh_rate_option">
    <div class="card-body">
      <div class="d-flex flex-wrap justify-content-between align-items-center gap-2 mb-2">
        <div>
          <h5 class="card-title mb-1">{{ $t('config.duo_fps_title') }}</h5>
          <p class="card-subtitle text-muted small mb-0">{{ $t('config.duo_fps_desc') }}</p>
        </div>
        <span class="badge rounded-pill" :class="followClientFps ? 'text-bg-primary' : 'text-bg-success'">
          {{ followClientFps ? $t('config.duo_badge_client_fps') : `${fpsBadgeText} (${$t('config.duo_badge_fixed_pc')})` }}
        </span>
      </div>

      <div class="form-check form-switch mt-3">
        <input
          class="form-check-input"
          type="checkbox"
          role="switch"
          id="duoFollowClientFps"
          v-model="followClientFps"
        />
        <label class="form-check-label fw-medium" for="duoFollowClientFps">
          {{ $t('config.duo_accept_client_fps') }}
        </label>
        <div class="form-text">{{ $t('config.duo_accept_client_fps_desc') }}</div>
      </div>

      <div v-show="!followClientFps" class="mt-3 pt-3 border-top" id="dd_manual_refresh_rate">
        <div class="form-label fw-medium mb-2">{{ $t('config.duo_preset_fps') }}</div>
        <div class="d-flex flex-wrap gap-2 mb-3">
          <button
            v-for="fps in FPS_PRESETS"
            :key="fps"
            type="button"
            class="btn btn-sm duo-preset-chip"
            :class="!isCustomFps && selectedFpsPreset === String(fps) ? 'btn-primary' : 'btn-outline-secondary'"
            @click="selectFpsPreset(fps)"
          >
            <span class="fw-semibold">{{ fps }} FPS</span>
          </button>
        </div>

        <div class="p-3 rounded duo-custom-box" :class="{ 'duo-custom-box-active': isCustomFps }">
          <div class="form-check mb-2">
            <input
              class="form-check-input"
              type="checkbox"
              id="duoCustomFpsCheck"
              :checked="isCustomFps"
              @change="onCustomFpsToggle"
            />
            <label class="form-check-label fw-medium" for="duoCustomFpsCheck">
              {{ $t('config.duo_custom_fps') }}
            </label>
          </div>
          <div class="row g-2 align-items-end">
            <div class="col-6 col-sm-4">
              <label for="duoCustomFpsInput" class="form-label small mb-1">FPS (15–480)</label>
              <input
                id="duoCustomFpsInput"
                type="number"
                min="15"
                max="480"
                step="1"
                class="form-control form-control-sm"
                v-model="customFps"
                @input="applyCustomFpsInput"
              />
            </div>
          </div>
          <div v-if="fpsError" class="text-danger small mt-2">
            {{ $t('config.duo_custom_fps_invalid') }}
          </div>
          <div class="form-text mt-2">{{ $t('config.duo_fixed_fps_hint') }}</div>
        </div>
      </div>
    </div>
  </div>

  <!--max_bitrate-->
  <div class="mb-3">
    <label for="max_bitrate" class="form-label">{{ $t("config.max_bitrate") }}</label>
    <input type="number" class="form-control" id="max_bitrate" placeholder="0" v-model="config.max_bitrate" />
    <div class="form-text">{{ $t("config.max_bitrate_desc") }}</div>
  </div>
</template>

<style scoped>
.duo-display-card {
  border: 1px solid var(--bs-border-color);
  background-color: var(--bs-tertiary-bg);
}

.duo-preset-chip {
  border-radius: 999px;
  padding-inline: 0.85rem;
}

.duo-custom-box {
  border: 1px solid var(--bs-border-color);
  background-color: var(--bs-body-bg);
  transition: border-color 0.15s ease, box-shadow 0.15s ease;
}

.duo-custom-box-active {
  border-color: var(--bs-primary);
  box-shadow: 0 0 0 1px rgba(var(--bs-primary-rgb), 0.25);
}
</style>
