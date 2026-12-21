## Instalação

O YAML que fica no ESPHome é apenas a configuração local. Toda a lógica do firmware ESPHome está em `esphome/snifzig.yaml` neste repositório e é carregada automaticamente como pacote remoto.

O ficheiro local `snifzig.yaml` contém apenas as opções específicas da instalação:

- `snifzig_branch`: branch do GitHub a utilizar. Se o nome da branch mudar, atualiza esta linha.
- `external_antenna`: `false` para antena interna ou `true` para antena externa.
- `ntfy_publish_url` e `ntfy_authorization`: destino e autorização do ntfy.
- `snifzig_wifi_ssid` e `snifzig_wifi_password`: credenciais obtidas localmente através de `!secret`.

O pacote remoto e o componente C++ usam `refresh: 0s`: o ESPHome consulta o GitHub em cada validação/compilação, em vez de depender do intervalo de cache. Isto é adequado para desenvolvimento ativo, mas pode provocar consultas frequentes se o Dashboard estiver continuamente a validar a configuração.

No `secrets.yaml`, define:

```yaml
wifi_ssid: "NOME_DA_REDE_2.4_GHZ"
wifi_password: "PALAVRA_PASSE"
```

Para a primeira passagem do sniffer ao router usa USB para instalar também a tabela de partições. Para OTA posteriores toca brevemente em BOOT.

## LED e botão

- Em modo Zigbee, um pulso por segundo quando associado e um pulso a cada 400 ms enquanto estiver sem rede. Em modo Wi-Fi, três pulsos a cada dois segundos enquanto aguarda ligação e luz fixa durante a manutenção OTA com ligação.
- BOOT curto e soltar abre Wi-Fi/OTA por dez minutos. Se a ligação falhar durante 30 segundos, liga-te à rede aberta Snifzig. No portal, seleciona uma rede detetada ou introduz um SSID oculto e indica a palavra-passe dessa rede, se aplicável. A OTA está disponível sem palavra-passe durante a janela Wi-Fi.
- Mantém BOOT durante seis segundos e solta. O pedido também fecha a janela de manutenção Wi-Fi. Abre primeiro a entrada no coordenador. O reset da associação reinicia o dispositivo.
- Durante envio por Wi-Fi o LED apaga-se quando há ligação. O router fica temporariamente indisponível durante o envio e a manutenção. A stack Zigbee para antes de ativar o Wi-Fi e só é reiniciada depois de o Wi-Fi desligar. Nenhuma destas pausas ordena a saída da rede.

## Botão Abrir Wi-Fi no Home Assistant

Instala o firmware. O Snifzig anuncia o cluster Zigbee On/Off no endpoint 2 com o perfil de tomada da Espressif. O C6 funciona como router Zigbee. Com a descoberta Home Assistant ativa, o Zigbee2MQTT pode expor um interruptor através da definição automática. Se já estava emparelhado, repete a entrevista para atualizar os clusters. Ligar o interruptor abre a mesma janela de manutenção de dez minutos do BOOT curto. O conversor externo snifzig.mjs é opcional para quem preferir um botão com o nome Abrir Wi-Fi.

Para ver **Hora do Snifzig** em Zigbee2MQTT, instala ou atualiza o conversor externo `zigbee2mqtt/snifzig.mjs` e repete a entrevista para descobrir o cluster Time no endpoint 1. O conversor lê a hora do C6 por Zigbee na configuração, de hora a hora e ao atualizar manualmente o campo.

Se a transição de rádio bloquear, o firmware pode reiniciar e abrir a janela Wi-Fi de recuperação de dez minutos. Um reinício perde as estatísticas em RAM.

## Relatório diário

O relatório é fechado **todos os dias às 12:00, hora local de Portugal continental**. No arranque normal, o Wi-Fi tem até 60 segundos para ligar e receber uma confirmação NTP antes de iniciar Zigbee. Se falhar, tenta novamente uma hora depois. O envio diário também pede uma nova sincronização na própria ligação Wi-Fi. Se a hora ficar válida depois do meio-dia, o equipamento pode enviar o relatório logo nessa sessão.

O primeiro relatório cobre o período desde o arranque até às 12:00 seguintes. Depois, cada janela vai das 12:00 às 12:00. Se o Wi-Fi ou ntfy falhar ao meio-dia, o relatório fica pendente e o envio é tentado novamente de hora a hora. O router regressa a Zigbee depois de cada tentativa.

### Conteúdo

O ntfy envia uma mensagem com duas linhas: pacotes unicast encaminhados e ligações observadas na janela. Cada endereço IEEE conta uma vez. Um equipamento observado como filho conta apenas nessa categoria. A fila em RAM conserva até dois relatórios pendentes; um reinício perde essa fila.

### Temperatura e afinação

Atualiza o conversor externo `zigbee2mqtt/snifzig.mjs` no Zigbee2MQTT. Depois de instalar o firmware, reconfigura o dispositivo para ligar o cluster de temperatura ao coordenador. O Snifzig publica uma leitura a cada cinco minutos em Zigbee e volta a publicar depois de regressar do Wi-Fi. O campo Afinação soma um ajuste em °C à leitura apresentada (inicialmente 0, passo de 0,1). O ajuste fica guardado por dispositivo no Zigbee2MQTT.
