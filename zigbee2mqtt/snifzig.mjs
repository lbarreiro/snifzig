import * as exposes from 'zigbee-herdsman-converters/lib/exposes';

import {Zcl} from 'zigbee-herdsman';
import {deviceAddCustomCluster, poll} from 'zigbee-herdsman-converters/lib/modernExtend';

const readClock = (device) => device.getEndpoint(1).read('genTime', ['time']);
const offset = (device) => device.meta.snifzigTemperatureOffset ?? 0;
const adjusted = (raw, correction) => Math.round((raw + correction * 100) / 10) / 10;
const lisbon = new Intl.DateTimeFormat('pt-PT', {
    timeZone: 'Europe/Lisbon', dateStyle: 'short', timeStyle: 'medium',
});

const meshKeys = ['filhos_ligados', 'vizinhos_observados', 'tramas_reencaminhadas', 'ultima_trama'];
const meshCluster = 'snifzigMesh';
const meshDefinition = {
    ID: 0xfc31, name: meshCluster,
    attributes: {snapshot: {ID: 0, name: 'snapshot', type: Zcl.DataType.OCTET_STR}},
    commands: {}, commandsResponse: {},
};
const readMesh = (device) => device.getEndpoint(1).read(meshCluster, ['snapshot']);

function decodeMesh(bytes) {
    if (!Buffer.isBuffer(bytes) && !(bytes instanceof Uint8Array) && !Array.isArray(bytes)) return;
    const value = Buffer.from(bytes);
    if (value.length !== 31 || value[0] > 10) return;
    const count = value[0];
    const children = Array.from({length: count}, (_, i) =>
        '0x' + value.readUInt16LE(11 + 2 * i).toString(16).toUpperCase().padStart(4, '0'));
    const time = value.readUInt32LE(7);
    return {
        filhos_ligados: count ? count + ' · ' + children.join(', ') : '0',
        vizinhos_observados: value.readUInt16LE(1),
        tramas_reencaminhadas: value.readUInt32LE(3),
        ultima_trama: time === 0 ? 'Nenhuma desde o arranque' : time === 0xffffffff ? 'Hora indisponível' :
            lisbon.format(new Date(Date.UTC(2000, 0, 1) + time * 1000)),
    };
}

export default {
    zigbeeModel: ['Snifzig'],
    model: 'Snifzig',
    vendor: 'lbarreiro',
    description: 'Router Zigbee com janela de manutenção Wi-Fi',
    extend: [
        deviceAddCustomCluster(meshCluster, meshDefinition),
        poll({key: 'hora_snifzig', defaultIntervalSeconds: 3600, poll: readClock}),
    ],
    configure: async (device, coordinatorEndpoint) => {
        device.addCustomCluster(meshCluster, meshDefinition);
        await readClock(device);
        await device.getEndpoint(1).bind('msTemperatureMeasurement', coordinatorEndpoint);
        await device.getEndpoint(1).bind(meshCluster, coordinatorEndpoint);
        await readMesh(device);
    },
    fromZigbee: [{
        cluster: meshCluster,
        type: ['attributeReport', 'readResponse'],
        convert: (_model, msg) => decodeMesh(msg.data.snapshot),
    }, {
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
        exposes.presets.text('filhos_ligados', exposes.access.STATE_GET).withLabel('Filhos ligados'),
        exposes.presets.numeric('vizinhos_observados', exposes.access.STATE_GET).withLabel('Vizinhos observados')
            .withDescription('Vizinhos na última leitura completa, incluindo o coordenador e excluindo filhos'),
        exposes.presets.numeric('tramas_reencaminhadas', exposes.access.STATE_GET).withLabel('Tramas reencaminhadas')
            .withDescription('Total desde o arranque'),
        exposes.presets.text('ultima_trama', exposes.access.STATE_GET).withLabel('Última trama')
            .withDescription('Hora da leitura que detetou o último encaminhamento, com resolução de um minuto'),
        exposes.presets.temperature().withLabel('Temperatura').withAccess(exposes.access.STATE_GET),
        exposes.presets.numeric('afinacao', exposes.access.ALL).withLabel('Afinação')
            .withUnit('°C').withValueMin(-30).withValueMax(30).withValueStep(0.1),
        exposes.presets.text('hora_snifzig', exposes.access.STATE_GET)
            .withLabel('Hora do Snifzig').withDescription('Data e hora do equipamento em Portugal continental'),
        exposes.presets.enum('abrir_wifi', exposes.access.SET, ['abrir'])
            .withLabel('Abrir Wi-Fi').withDescription('Abre o Wi-Fi para OTA durante dez minutos'),
    ],
    toZigbee: [{
        key: meshKeys,
        convertGet: async (_entity, _key, meta) => { await readMesh(meta.device); },
    }, {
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
