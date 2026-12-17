import * as exposes from 'zigbee-herdsman-converters/lib/exposes';

import {poll} from 'zigbee-herdsman-converters/lib/modernExtend';

const readClock = (device) => device.getEndpoint(1).read('genTime', ['time']);
const lisbon = new Intl.DateTimeFormat('pt-PT', {
    timeZone: 'Europe/Lisbon', dateStyle: 'short', timeStyle: 'medium',
});

export default {
    zigbeeModel: ['Snifzig'],
    model: 'Snifzig',
    vendor: 'lbarreiro',
    description: 'Router Zigbee com janela de manutenção Wi-Fi',
    extend: [poll({key: 'hora_snifzig', defaultIntervalSeconds: 3600, poll: readClock})],
    configure: async (device) => { await readClock(device); },
    fromZigbee: [{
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
        exposes.presets.text('hora_snifzig', exposes.access.STATE_GET)
            .withLabel('Hora do Snifzig').withDescription('Data e hora do equipamento em Portugal continental'),
        exposes.presets.enum('abrir_wifi', exposes.access.SET, ['abrir'])
            .withLabel('Abrir Wi-Fi').withDescription('Abre o Wi-Fi para OTA durante dez minutos'),
    ],
    toZigbee: [{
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
