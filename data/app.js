function led(value, badWhenTrue) {
	const isBad = badWhenTrue ? value : !value;
	const cls = isBad ? 'led-red' : 'led-green';
	return '<span class="led ' + cls + '"></span>';
}

function formatElapsedDuration(nanoseconds) {
	const elapsedSeconds = Math.max(0, Math.floor(Number(nanoseconds) / 1000000000));
	if (!Number.isFinite(elapsedSeconds)) {
		return '0s';
	}
	if (elapsedSeconds < 60) {
		return elapsedSeconds + 's';
	}

	const pad = function (value) {
		return value < 10 ? '0' + value : String(value);
	};
	const minutes = Math.floor(elapsedSeconds / 60);
	const seconds = elapsedSeconds % 60;
	if (elapsedSeconds < 3600) {
		return pad(minutes) + ':' + pad(seconds);
	}

	const hours = Math.floor(elapsedSeconds / 3600);
	return pad(hours) + ':' + pad(minutes % 60) + ':' + pad(seconds);
}

function ledWithElapsedDuration(value, badWhenTrue, elapsedNanoseconds) {
	return led(value, badWhenTrue) + (value
		? '<span class="elapsed-duration">' + formatElapsedDuration(elapsedNanoseconds) + '</span>'
		: '');
}

function formatAudioLevel(isValid, levelDbfs) {
	const numericLevel = Number(levelDbfs);
	return isValid && Number.isFinite(numericLevel)
		? '<span class="audio-level">' + numericLevel.toFixed(1) + ' dBFS</span>'
		: 'n/a';
}

function toggleSettingsPanel() {
	const panel = document.getElementById('settings-panel');
	const button = document.getElementById('settings-toggle');
	if (!panel || !button) {
		return;
	}

	const collapsed = panel.classList.toggle('is-collapsed');
	panel.inert = collapsed;
	panel.setAttribute('aria-hidden', String(collapsed));
	button.setAttribute('aria-expanded', String(!collapsed));
	const label = collapsed ? 'Show settings' : 'Hide settings';
	button.setAttribute('aria-label', label);
	button.title = label;
}

async function saveSetting(sourceName, settingName, value) {
	try {
		const payload = JSON.stringify({ source: sourceName, setting: settingName, value: value });
		const res = await fetch('/settings', {
			method: 'POST',
			headers: { 'Content-Type': 'application/json' },
			body: payload
		});
		if (!res.ok) {
			const errorText = await res.text();
			console.warn('[saveSetting] non-OK response', res.status, errorText);
			setStatusMessage('Unable to save ' + settingName + ' for ' + sourceName + '.', true, 2200);
			return false;
		}
		await res.text();
		setStatusMessage('Saved ' + settingName + ' for ' + sourceName + '.', false, 2200);
		return true;
	} catch (e) {
		console.warn('[saveSetting] exception', e);
		setStatusMessage('Save failed for ' + settingName + '.', true, 2200);
		return false;
	}
}

function setRowButtonsEnabled(row, enabled) {
	if (!row) {
		return;
	}
	const actionButton = row.querySelector('.action-button');
	const cancelButton = row.querySelector('.cancel-button');
	if (actionButton) {
		actionButton.disabled = !enabled;
	}
	if (cancelButton) {
		cancelButton.disabled = !enabled;
	}
}

function setSliderFill(rangeEl) {
	const min = parseFloat(rangeEl.min);
	const max = parseFloat(rangeEl.max);
	const val = parseFloat(rangeEl.value);
	const percent = max > min ? ((val - min) / (max - min)) * 100 : 0;
	rangeEl.style.background =
		'linear-gradient(to right, #4c7bff 0%, #4c7bff ' + percent + '%, #3a3a3a ' + percent + '%, #3a3a3a 100%)';
}

async function saveRowSettings(row) {
	const rowInputs = row ? Array.from(row.querySelectorAll('input[data-setting]')) : [];
	const changedInputs = rowInputs.filter(function (input) {
		return input.value !== input.dataset.lastValue;
	});

	setRowButtonsEnabled(row, false);
	for (const input of changedInputs) {
		const parsedValue = parseInt(input.value, 10);
		if (!Number.isNaN(parsedValue)) {
			const saved = await saveSetting(input.dataset.sourceName, input.dataset.setting, parsedValue);
			if (saved) {
				input.dataset.lastValue = String(parsedValue);
			}
		}
	}

	const hasChanges = rowInputs.some(function (input) {
		return input.value !== input.dataset.lastValue;
	});
	row.classList.toggle('editing', hasChanges);
	setRowButtonsEnabled(row, hasChanges);
}

function createNumberInput(value, settingName, minValue, maxValue, stepValue, row) {
	const input = document.createElement('input');
	input.type = 'number';
	input.value = value;
	input.dataset.setting = settingName;
	input.dataset.lastValue = String(value);
	input.min = minValue;
	input.max = maxValue;
	input.step = stepValue;
	input.className = 'setting-input';
	input.addEventListener('focus', function () {
		this.dataset.lastValue = this.value;
		if (row) {
			row.classList.add('editing');
		}
	});
	input.addEventListener('keydown', function (event) {
		if (event.key === 'Enter') {
			event.preventDefault();
			const parsedValue = parseInt(this.value, 10);
			if (Number.isNaN(parsedValue)) {
				return;
			}
			const clampedValue = Math.min(Math.max(parsedValue, parseInt(this.min, 10)), parseInt(this.max, 10));
			this.value = clampedValue;
			saveRowSettings(row);
		}
	});
	input.addEventListener('change', function () {
		const parsedValue = parseInt(this.value, 10);
		if (Number.isNaN(parsedValue)) {
			this.value = this.dataset.lastValue || 0;
			return;
		}
		const clampedValue = Math.min(Math.max(parsedValue, parseInt(this.min, 10)), parseInt(this.max, 10));
		this.value = clampedValue;
		if (row) {
			row.classList.add('editing');
		}
		const linkedRange = row ? row.querySelector('input[type="range"][data-slider-for="' + settingName + '"]') : null;
		if (linkedRange) {
			linkedRange.value = clampedValue;
			setSliderFill(linkedRange);
		}
	});
	return input;
}

function createSliderControl(value, settingName, minValue, maxValue, stepValue, row, sourceName) {
	const wrapper = document.createElement('div');
	wrapper.className = 'slider-control';

	const range = document.createElement('input');
	range.type = 'range';
	range.min = minValue;
	range.max = maxValue;
	range.step = stepValue;
	range.value = value;
	range.className = 'obs-slider';
	range.dataset.sliderFor = settingName;

	const number = createNumberInput(value, settingName, minValue, maxValue, stepValue, row);
	number.dataset.sourceName = sourceName;

	setSliderFill(range);

	range.addEventListener('input', function () {
		number.value = this.value;
		setSliderFill(this);
		number.dispatchEvent(new Event('input', { bubbles: true }));
	});

	wrapper.appendChild(range);
	wrapper.appendChild(number);
	return wrapper;
}

function setConnected(connected) {
	document.getElementById('offline-banner').classList.toggle('hidden', connected);
}


const toasts = new Map();

function showToast(key, message, isError, autoHideMs) {
	let toast = toasts.get(key);
	if (!toast) {
		toast = document.createElement('div');
		toasts.set(key, toast);
		document.getElementById('toast-stack').prepend(toast);
	}
	toast.className = isError ? 'toast error' : 'toast';
	toast.textContent = message;
	window.clearTimeout(toast.hideTimer);
	if (autoHideMs !== undefined) {
		toast.hideTimer = window.setTimeout(function () { removeToast(key); }, autoHideMs);
	}
}

function removeToast(key) {
	const toast = toasts.get(key);
	if (toast) {
		window.clearTimeout(toast.hideTimer);
		toast.remove();
		toasts.delete(key);
	}
}

function setStatusMessage(message, isError, autoHideMs) {
	showToast(message, message, isError, autoHideMs);
}

let previousAlarms = new Set();

function showAlarms(sources) {
	const currentAlarms = new Set();

	for (const src of sources) {
		const checks = {
			Freeze: src.freeze_detected,
			Black: src.black_detected,
			Silence: src.audio_valid && src.silence_detected
		};

		for (const [type, active] of Object.entries(checks)) {
			const key = 'alarm:' + src.source + ':' + type;
			if (active) currentAlarms.add(key);
			if (!!active === previousAlarms.has(key)) continue; // no change

			removeToast(key); // so the new one appears on top
			showToast(key, src.source + ': ' + type + (active ? ' alarm' : ' cleared'), !!active, 5000);
		}
	}

	previousAlarms = currentAlarms;
}


var amount_of_monitored_sources = 0;
async function updateStatus() {
	try {
		const res = await fetch('/status', { cache: 'no-store', signal: AbortSignal.timeout(2000) });
		if (!res.ok){
			setConnected(false)
			return
		}
		
		const sources = await res.json();
		setConnected(true)

		setConnected(true)
		showAlarms(sources);

		const settingsBody = document.getElementById('settings-body');
		const statusBody = document.getElementById('status-body');
		const hasPendingEdit = Array.from(settingsBody.querySelectorAll('tr[data-source]')).some(function (row) {
			return row.classList.contains('editing');
		});
		statusBody.innerHTML = '';

		if (!Array.isArray(sources) || sources.length === 0) {
			settingsBody.innerHTML = '<tr><td colspan="10"><em>No monitored sources</em></td></tr>';
			statusBody.innerHTML = '<tr><td colspan="11"><em>No monitored sources</em></td></tr>';
			setStatusMessage('No sources are currently being monitored.', true, 2200);
			return;
		}
		if (amount_of_monitored_sources != sources.length){
			setStatusMessage('Monitoring ' + sources.length + ' sources.', false, 2200)
			amount_of_monitored_sources = sources.length
		}
		
		
		if (hasPendingEdit) {
			for (const src of sources) {
				const statusRow = document.createElement('tr');
				statusRow.innerHTML =
					'<td>' + src.source + '</td>' +
					'<td>' + src.format + '</td>' +
					'<td>' + src.luma_average + '</td>' +
					'<td>' + ledWithElapsedDuration(src.is_black, true, src.black_elapsed_ns) + '</td>' +
					'<td>' + led(src.black_detected, true) + '</td>' +
					'<td>' + led(src.freeze_check_valid, false) + '</td>' +
					'<td>' + ledWithElapsedDuration(src.frames_match, true, src.freeze_elapsed_ns) + '</td>' +
					'<td>' + led(src.freeze_detected, true) + '</td>' +
					'<td>' + formatAudioLevel(src.audio_valid, src.audio_level_dbfs) + '</td>' +
					'<td>' + (src.audio_valid ? ledWithElapsedDuration(src.is_silent, true, src.silence_elapsed_ns) : 'n/a') + '</td>' +
					'<td>' + (src.audio_valid ? led(src.silence_detected, true) : 'n/a') + '</td>';
				statusBody.appendChild(statusRow);
			}
			return;
		}

		const existingRows = new Map();
		settingsBody.querySelectorAll('tr[data-source]').forEach(function (row) {
			existingRows.set(row.dataset.source, row);
		});

		settingsBody.innerHTML = '';

		for (const src of sources) {
			const settingsRow = existingRows.get(src.source) || document.createElement('tr');
			settingsRow.dataset.source = src.source;
			settingsRow.classList.remove('editing');
			if (!settingsRow.isConnected) {
				settingsRow.innerHTML = '';
			}

			if (settingsRow.children.length === 0) {
				const sourceCell = document.createElement('td');
				sourceCell.textContent = src.source;
				settingsRow.appendChild(sourceCell);

				const blackThresholdCell = document.createElement('td');
				blackThresholdCell.appendChild(
					createSliderControl(src.black_threshold, 'black_threshold', 0, 255, 1, settingsRow, src.source)
				);
				settingsRow.appendChild(blackThresholdCell);

				const blackDurationCell = document.createElement('td');
				const blackDurationInput = createNumberInput(src.black_duration_seconds, 'black_duration_seconds', 1, 60, 1, settingsRow);
				blackDurationInput.dataset.sourceName = src.source;
				blackDurationCell.appendChild(blackDurationInput);
				settingsRow.appendChild(blackDurationCell);

				const freezeDiffCell = document.createElement('td');
				freezeDiffCell.appendChild(
					createSliderControl(src.freeze_pixel_diff_threshold, 'freeze_pixel_diff_threshold', 0, 255, 1, settingsRow, src.source)
				);
				settingsRow.appendChild(freezeDiffCell);

				const freezeMatchCell = document.createElement('td');
				freezeMatchCell.appendChild(
					createSliderControl(src.freeze_match_percent, 'freeze_match_percent', 90, 100, 1, settingsRow, src.source)
				);
				settingsRow.appendChild(freezeMatchCell);

				const freezeDurationCell = document.createElement('td');
				const freezeDurationInput = createNumberInput(src.freeze_duration_seconds, 'freeze_duration_seconds', 1, 60, 1, settingsRow);
				freezeDurationInput.dataset.sourceName = src.source;
				freezeDurationCell.appendChild(freezeDurationInput);
				settingsRow.appendChild(freezeDurationCell);

				const audioSilenceThresholdCell = document.createElement('td');
				audioSilenceThresholdCell.appendChild(
					createSliderControl(src.audio_silence_threshold_dbfs, 'audio_silence_threshold_dbfs', -96, 0, 1, settingsRow, src.source)
				);
				settingsRow.appendChild(audioSilenceThresholdCell);

				const audioSilenceDurationCell = document.createElement('td');
				const audioSilenceDurationInput = createNumberInput(
					src.audio_silence_duration_seconds,
					'audio_silence_duration_seconds',
					1,
					60,
					1,
					settingsRow
				);
				audioSilenceDurationInput.dataset.sourceName = src.source;
				audioSilenceDurationCell.appendChild(audioSilenceDurationInput);
				settingsRow.appendChild(audioSilenceDurationCell);

				const actionCell = document.createElement('td');
				actionCell.className = 'action-cell';
				let actionButton = document.createElement('button');
				actionButton.type = 'button';
				actionButton.className = 'action-button';
				actionButton.textContent = 'Save';
				actionButton.disabled = true;
				actionButton.addEventListener('click', function () {
					saveRowSettings(settingsRow);
				});
				let cancelButton = document.createElement('button');
				cancelButton.type = 'button';
				cancelButton.className = 'cancel-button';
				cancelButton.textContent = 'Cancel';
				cancelButton.disabled = true;
				cancelButton.addEventListener('click', function () {
					const rowInputs = settingsRow.querySelectorAll('input[data-setting]');
					rowInputs.forEach(function (input) {
						if (input.dataset.lastValue !== undefined) {
							input.value = input.dataset.lastValue;
						}
					});
					settingsRow.querySelectorAll('input[type="range"]').forEach(function (range) {
						const linkedNumber = settingsRow.querySelector('input[data-setting="' + range.dataset.sliderFor + '"]');
						if (linkedNumber) {
							range.value = linkedNumber.value;
							setSliderFill(range);
						}
					});
					settingsRow.classList.remove('editing');
					setRowButtonsEnabled(settingsRow, false);
				});
				actionCell.appendChild(actionButton);
				actionCell.appendChild(cancelButton);
				settingsRow.appendChild(actionCell);

				const notifyCell = document.createElement('td');
				for (const name of ['freeze', 'black', 'silence']) {
					const label = document.createElement('label');
					const box = document.createElement('input');
					box.type = 'checkbox';
					box.dataset.notify = 'notify_' + name;
					box.addEventListener('change', function () {
						saveSetting(src.source, box.dataset.notify, box.checked ? 1 : 0);
					});
					label.append(box, ' ' + name + ' ');
					notifyCell.appendChild(label);
				}
				settingsRow.appendChild(notifyCell);
				

				settingsRow.addEventListener('input', function (event) {
					if (!event.target || !event.target.matches('input[data-setting]')) {
						return;
					}
					const hasChanges = Array.from(settingsRow.querySelectorAll('input[data-setting]')).some(function (input) {
						return input.value !== input.dataset.lastValue;
					});
					if (hasChanges) {
						settingsRow.classList.add('editing');
						setRowButtonsEnabled(settingsRow, true);
					} else {
						settingsRow.classList.remove('editing');
						setRowButtonsEnabled(settingsRow, false);
					}
				});


			}

			settingsRow.querySelectorAll('input[data-notify]').forEach(function (box) {
				box.checked = src[box.dataset.notify];
			});

			settingsBody.appendChild(settingsRow);

			const statusRow = document.createElement('tr');
			statusRow.innerHTML =
				'<td>' + src.source + '</td>' +
				'<td>' + src.format + '</td>' +
				'<td>' + src.luma_average + '</td>' +
				'<td>' + ledWithElapsedDuration(src.is_black, true, src.black_elapsed_ns) + '</td>' +
				'<td>' + led(src.black_detected, true) + '</td>' +
				'<td>' + led(src.freeze_check_valid, false) + '</td>' +
				'<td>' + ledWithElapsedDuration(src.frames_match, true, src.freeze_elapsed_ns) + '</td>' +
				'<td>' + led(src.freeze_detected, true) + '</td>' +
				'<td>' + formatAudioLevel(src.audio_valid, src.audio_level_dbfs) + '</td>' +
				'<td>' + (src.audio_valid ? ledWithElapsedDuration(src.is_silent, true, src.silence_elapsed_ns) : 'n/a') + '</td>' +
				'<td>' + (src.audio_valid ? led(src.silence_detected, true) : 'n/a') + '</td>';
			statusBody.appendChild(statusRow);
		}
	} catch (e) {
		setConnected(false);
		console.warn(e);
	}
}


const PROVIDERS = [
	{ id: 'slack', name: 'Slack', prefix: '' },
	{ id: 'teams', name: 'Teams', prefix: 'teams_' }
];

async function loadNotifyConfig() {
	try {
		const res = await fetch('/notify-config', { cache: 'no-store' });
		if (!res.ok) return;
		const config = await res.json();
		document.getElementById('notify-extra-text').value = config.extra_text || '';

		PROVIDERS.forEach(function (provider) {
			const hint = document.getElementById(provider.id + '-webhook-status');
			const revealButton = document.getElementById(provider.id + '-webhook-reveal');
			const configured = config[provider.prefix + 'webhook_configured'];

			document.getElementById(provider.id + '-enabled').checked = !!config[provider.prefix + 'enabled'];
			hint.dataset.maskedText = configured
				? 'Current destination: ' + (config[provider.prefix + 'webhook_display'] || 'Webhook details hidden')
				: 'No webhook URL saved yet.';
			hint.textContent = hint.dataset.maskedText;
			revealButton.hidden = !configured;
			revealButton.textContent = 'Reveal URL';
			revealButton.dataset.revealed = 'false';
		});
	} catch (e) {
		console.warn('[loadNotifyConfig] exception', e);
	}
}

async function toggleWebhook(provider) {
	const button = document.getElementById(provider.id + '-webhook-reveal');
	const hint = document.getElementById(provider.id + '-webhook-status');
	if (button.dataset.revealed === 'true') {
		hint.textContent = hint.dataset.maskedText;
		button.dataset.revealed = 'false';
		button.textContent = 'Reveal URL';
		return;
	}

	button.disabled = true;
	try {
		const res = await fetch('/' + provider.id + '-webhook', { cache: 'no-store' });
		if (!res.ok) {
			setStatusMessage('Unable to reveal the webhook URL.', true, 2200);
			return;
		}
		const config = await res.json();
		if (!config.webhook_url) {
			await loadNotifyConfig();
			setStatusMessage('No webhook URL is currently saved.', true, 2200);
			return;
		}
		hint.textContent = 'Current destination: ' + config.webhook_url;
		button.dataset.revealed = 'true';
		button.textContent = 'Hide URL';
	} catch (e) {
		console.warn('[toggleWebhook] exception', e);
		setStatusMessage('Unable to reveal the webhook URL.', true, 2200);
	} finally {
		button.disabled = false;
	}
}

async function saveNotifyConfig() {
	const payload = { extra_text: document.getElementById('notify-extra-text').value };
	PROVIDERS.forEach(function (provider) {
		payload[provider.prefix + 'enabled'] = document.getElementById(provider.id + '-enabled').checked;
		const url = document.getElementById(provider.id + '-webhook').value.trim();
		if (url !== '') {
			payload[provider.prefix + 'webhook_url'] = url;
		}
	});
	try {
		const res = await fetch('/notify-config', {
			method: 'POST',
			headers: { 'Content-Type': 'application/json' },
			body: JSON.stringify(payload)
		});
		if (!res.ok) {
			setStatusMessage('Unable to save notification settings.', true, 2200);
			return;
		}
		PROVIDERS.forEach(function (provider) {
			document.getElementById(provider.id + '-webhook').value = '';
		});
		setStatusMessage('Notification settings saved.', false, 2200);
		await loadNotifyConfig();
	} catch (e) {
		console.warn('[saveNotifyConfig] exception', e);
		setStatusMessage('Notification settings save failed.', true, 2200);
	}
}

async function sendTest(provider) {
	try {
		const res = await fetch('/' + provider.id + '-test', { method: 'POST' });
		if (!res.ok) {
			setStatusMessage('Test message failed -- make sure a ' + provider.name + ' webhook URL is saved.', true, 2600);
			return;
		}
		setStatusMessage('Test message sent to ' + provider.name + '.', false, 2200);
	} catch (e) {
		console.warn('[sendTest] exception', e);
		setStatusMessage('Test message failed.', true, 2600);
	}
}

window.addEventListener('load', function () {
	updateStatus();
	setInterval(updateStatus, 500); // Updated to 500ms if desired
	loadNotifyConfig();

	const settingsToggle = document.getElementById('settings-toggle');
	const saveButton = document.getElementById('notify-save-button');
	if (settingsToggle) {
		settingsToggle.addEventListener('click', toggleSettingsPanel);
	}
	if (saveButton) {
		saveButton.addEventListener('click', saveNotifyConfig);
	}
	PROVIDERS.forEach(function (provider) {
		document.getElementById(provider.id + '-test-button').addEventListener('click', function () {
			sendTest(provider);
		});
		document.getElementById(provider.id + '-webhook-reveal').addEventListener('click', function () {
			toggleWebhook(provider);
		});
	});
});