import * as exposes from 'zigbee-herdsman-converters/lib/exposes';

import {poll} from 'zigbee-herdsman-converters/lib/modernExtend';

const readClock = (device) => device.getEndpoint(1).read('genTime', ['time']);
const offset = (device) => device.meta.snifzigTemperatureOffset ?? 0;
const adjusted = (raw, correction) => Math.round((raw + correction * 100) / 10) / 10;
const lisbon = new Intl.DateTimeFormat('pt-PT', {
    timeZone: 'Europe/Lisbon', dateStyle: 'short', timeStyle: 'medium',
});

export default {
    zigbeeModel: ['Snifzig'],
    model: 'Snifzig',
    vendor: 'lbarreiro',
    description: 'Router Zigbee com janela de manutenção Wi-Fi',
    extend: [poll({key: 'hora_snifzig', defaultIntervalSeconds: 3600, poll: readClock})],
    configure: async (device, coordinatorEndpoint) => {
        await readClock(device);
        await device.getEndpoint(1).bind('msTemperatureMeasurement', coordinatorEndpoint);
    },
    fromZigbee: [{
        cluster: 'msTemperatureMeasurement',
        type: ['attributeReport', 'readResponse'],
        convert: (_model, msg) => {
            const raw = msg.data.measuredValue;
            if (!Number.isFinite(raw) || raw === -32768) return;
            const correction = offset(msg.device);
            return {temperature: adjusted(raw, correction), afinacao: correction};
        },
    }, {
        cluster: 'genTime',
        type: ['attributeReport', 'readResponse'],
        convert: (_model, msg) => {
            const seconds = msg.data.time;
            if (typeof seconds !== 'number') return;
            return {hora_snifzig: seconds === 0xffffffff ? 'Por sincronizar' :
                lisbon.format(new Date(Date.UTC(2000, 0, 1) + seconds * 1000))};
        },
    }],
    exposes: [
        exposes.presets.temperature().withLabel('Temperatura').withAccess(exposes.access.STATE_GET),
        exposes.presets.numeric('afinacao', exposes.access.ALL).withLabel('Afinação')
            .withUnit('°C').withValueMin(-30).withValueMax(30).withValueStep(0.1),
        exposes.presets.text('hora_snifzig', exposes.access.STATE_GET)
            .withLabel('Hora do Snifzig').withDescription('Data e hora do equipamento em Portugal continental'),
        exposes.presets.enum('abrir_wifi', exposes.access.SET, ['abrir'])
            .withLabel('Abrir Wi-Fi').withDescription('Abre o Wi-Fi para OTA durante dez minutos'),
    ],
    toZigbee: [{
        key: ['temperature'],
        convertGet: async (_entity, _key, meta) => {
            await meta.device.getEndpoint(1).read('msTemperatureMeasurement', ['measuredValue']);
        },
    }, {
        key: ['afinacao'],
        convertSet: async (_entity, _key, value, meta) => {
            if (typeof value !== 'number' || !Number.isFinite(value) || Math.abs(value) > 30)
                throw new Error('Afinação deve estar entre -30 e 30 °C');
            const correction = Math.round(value * 10) / 10;
            const previous = offset(meta.device);
            meta.device.meta.snifzigTemperatureOffset = correction;
            try {
                await meta.device.save();
            } catch (error) {
                meta.device.meta.snifzigTemperatureOffset = previous;
                throw error;
            }
            const raw = meta.device.getEndpoint(1).getClusterAttributeValue('msTemperatureMeasurement', 'measuredValue');
            const state = {afinacao: correction};
            if (Number.isFinite(raw) && raw !== -32768) state.temperature = adjusted(raw, correction);
            return {state};
        },
        convertGet: async (_entity, _key, meta) => {
            await meta.device.getEndpoint(1).read('msTemperatureMeasurement', ['measuredValue']);
        },
    }, {
        key: ['hora_snifzig'],
        convertGet: async (_entity, _key, meta) => { await readClock(meta.device); },
    }, {
        key: ['abrir_wifi'],
        convertSet: async (entity, key, value, meta) => {
            if (value !== 'abrir') throw new Error('Valor esperado: abrir');
            await meta.device.getEndpoint(2).command('genOnOff', 'on', {}, {});
        },
    }],
};
