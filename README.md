# Snifzig

Router e analisador Zigbee para o Seeed Studio XIAO ESP32-C6 (ESPHome com ESP-IDF). O firmware arranca em Zigbee, procura a rede nos canais Zigbee e reutiliza a associação guardada. No primeiro emparelhamento abre a entrada de dispositivos no Zigbee2MQTT.

## Instalação

Configuração local para testar a branch:

```yaml
substitutions:
  ntfy_publish_url: !secret snifzig_ntfy_url
  external_antenna: "false"
packages:
  snifzig: github://lbarreiro/snifzig/snifzig.yaml@feature/router-diario
```

No secrets.yaml mantém snifzig_wifi_ssid e snifzig_wifi_password. Define snifzig_ntfy_url com o URL completo do tópico. Se necessário, define também a substituição ntfy_authorization. A opção external_antenna é false para a antena interna e true para uma antena externa ligada. Para a primeira passagem do sniffer ao router usa USB para instalar também a tabela de partições. Para OTA posteriores toca brevemente em BOOT.

## LED e botão

- Em modo Zigbee, um pulso por segundo quando associado e um pulso a cada 400 ms enquanto estiver sem rede. Em modo Wi-Fi, três pulsos a cada dois segundos enquanto aguarda ligação e luz fixa durante a manutenção OTA com ligação.
- BOOT curto e soltar abre Wi-Fi/OTA por dez minutos. Se a ligação falhar durante 30 segundos, liga-te à rede aberta Snifzig. No portal, seleciona uma rede detetada ou introduz um SSID oculto e indica a palavra-passe dessa rede, se aplicável. A OTA está disponível sem palavra-passe durante a janela Wi-Fi.
- Mantém BOOT durante seis segundos e solta. O pedido também fecha a janela de manutenção Wi-Fi. Abre primeiro a entrada no coordenador. O reset da associação reinicia o dispositivo.
- Durante envio por Wi-Fi o LED apaga-se quando há ligação. O router fica temporariamente indisponível durante o envio e a manutenção. A stack Zigbee para antes de ativar o Wi-Fi e só é reiniciada depois de o Wi-Fi desligar. Nenhuma destas pausas ordena a saída da rede.

## Botão Abrir Wi-Fi no Home Assistant

Instala o firmware. O Snifzig anuncia o cluster Zigbee On/Off no endpoint 2 com o perfil de tomada da Espressif. O C6 funciona como router Zigbee. Com a descoberta Home Assistant ativa, o Zigbee2MQTT pode expor um interruptor através da definição automática. Se já estava emparelhado, repete a entrevista para atualizar os clusters. Ligar o interruptor abre a mesma janela de manutenção de dez minutos do BOOT curto. O conversor externo snifzig.mjs é opcional para quem preferir um botão com o nome Abrir Wi-Fi.

Se a transição de rádio bloquear, o firmware pode reiniciar e abrir a janela Wi-Fi de recuperação de dez minutos. Um reinício perde as estatísticas em RAM.

## Relatório

A cada 24 horas desde o arranque, o C6 fecha o período e envia texto diretamente para ntfy. Faz uma leitura da tabela de vizinhos por minuto, agrupada por endereço IEEE. Mostra o endereço curto atual, minutos estimados como filho direto e como outro vizinho, períodos de observação, RSSI médio e LQI médio/mínimo. Um dispositivo pode permanecer na tabela durante o seu timeout. As interrupções de observação podem separar períodos.

Os contadores MAC, quando fornecidos pelo SDK, incluem tráfego local e encaminhado. RX é o total de tramas recebidas, TX são pedidos de transmissão. A contagem de falhas refere-se a unicast. Não existe atribuição de mensagens encaminhadas a cada sensor neste relatório.

O relatório é dividido em partes abaixo de 4 kB. Só uma resposta HTTP 2xx confirma uma parte. Se o Wi-Fi ou ntfy falhar, volta a Zigbee e tenta as partes pendentes uma hora depois. Fecha cada período diário em RAM mesmo durante o atraso. Conserva até dois relatórios pendentes mais o período em curso. Se a fila estiver cheia, regista a omissão do novo período no log e no próximo relatório que conseguir guardar. Uma resposta perdida após aceitação pelo servidor pode duplicar a parte. A numeração identifica-a. Os dados e o relatório pendente ficam em RAM e perdem-se com corte de energia, reinício ou instalação OTA. As credenciais Zigbee são persistentes.
