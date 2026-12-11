import * as exposes from 'zigbee-herdsman-converters/lib/exposes';

export default {
    zigbeeModel: ['Snifzig'],
    model: 'Snifzig',
    vendor: 'lbarreiro',
    description: 'Router Zigbee com janela de manutenção Wi-Fi',
    fromZigbee: [],
    exposes: [
        exposes.presets.enum('abrir_wifi', exposes.access.SET, ['abrir'])
            .withLabel('Abrir Wi-Fi').withDescription('Abre o Wi-Fi para OTA durante dez minutos'),
    ],
    toZigbee: [{
        key: ['abrir_wifi'],
        convertSet: async (entity, key, value, meta) => {
            if (value !== 'abrir') throw new Error('Valor esperado: abrir');
            await meta.device.getEndpoint(2).command('genOnOff', 'on', {}, {});
        },
    }],
};
