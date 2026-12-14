# Beer Monitor – Monitoramento e controle da fermentação de cerveja

Projeto desenvolvido no semestre 2026/2, no âmbito das disciplinas de **Desenvolvimento de Aplicações para Internet das Coisas** e **Oficina de Integração**, do curso de Engenharia de Computação da Universidade Tecnológica Federal do Paraná (UTFPR), Campus Pato Branco.

## Integrantes

Todos os integrantes participaram de forma colaborativa em todas as etapas do projeto (hardware e montagem da PCB, firmware embarcado, integração MQTT/nuvem, testes de bancada e documentação):

- Erik Suzuki
- Pedro Antonio Santini
- Amarildo Piovesan Junior

## Sobre o projeto

O Beer Monitor surgiu de uma demanda de cervejeiros caseiros, no contexto de uma atividade de extensão universitária. O professor Marcelo participou do levantamento dos requisitos como representante dos cervejeiros.

O ESP32 DevKit V1 (30 pinos) controla a temperatura do mosto e recebe, por Wi-Fi, as leituras de densidade e temperatura enviadas pelo densímetro flutuante iSpindel. O cervejeiro escolhe quando avançar de etapa combinando critérios de tempo, temperatura no alvo e densidade, em modo **OU** ou **E**.

Pelo portal local, o cervejeiro busca redes Wi-Fi disponíveis, configura a receita, a histerese e os tempos do sistema (incluindo os tempos de proteção do compressor). Ele consulta as leituras na tela TFT e acompanha o processo a distância pelo painel web hospedado em uma máquina virtual na Oracle Cloud. Se a Internet cair, o controle continua funcionando normalmente e o ESP32 guarda as medições em memória flash para reenviá-las em ordem cronológica quando a conexão voltar.

## Arquitetura

```mermaid
flowchart TD
    Sensor["DS18B20"] -->|1-Wire| Controle["Controle térmico"]
    Ispindel["iSpindel"] -->|HTTP pelo Wi-Fi local| ESP["ESP32: leituras e receitas"]
    Local["Navegador no AP local"] <-->|HTTP| ESP
    ESP -->|Alvo da etapa e fallback| Controle
    Controle -->|GPIO 26 e 25| Reles["Relés de aquecimento e refrigeração"]
    Controle -->|Estado e saídas| ESP
    ESP -->|Telemetria local| TFT["Tela TFT com touch (consulta)"]
    ESP <-->|MQTT pelo Wi-Fi externo| Broker["Broker Mosquitto (VM Oracle Cloud)"]
    Broker <--> Backend["Serviço Node.js/TS + InfluxDB"]
    Backend <-->|HTTP da aplicação| Painel["Navegador remoto"]
```

O ESP32 cria o ponto de acesso (AP) do fermentador. O iSpindel e o celular entram nessa rede. Em paralelo, a interface estação (STA) do ESP32 conecta-se ao roteador de 2,4 GHz para alcançar a máquina virtual (VM) hospedada na **Oracle Cloud**. As duas interfaces compartilham o rádio e passam a usar o canal do roteador. Quem autentica no broker é o ESP32. O iSpindel precisa alcançar apenas o endereço local do ESP32.

Na VM da Oracle Cloud, o broker **Eclipse Mosquitto** (MQTT 3.1.1) recebe a telemetria e encaminha comandos entre o ESP32 e o serviço em **Node.js/TypeScript**, que grava as leituras históricas no banco de dados de séries temporais **InfluxDB** e as consulta para montar os gráficos do painel web remoto.

As tarefas FreeRTOS compartilham as últimas leituras por filas. O receptor HTTP pode atualizar a densidade e a temperatura do iSpindel enquanto o controlador continua verificando o DS18B20. A tarefa de receita altera a temperatura-alvo. A tarefa de controle é a única responsável pelos GPIOs dos relés. Na partida, o firmware inicializa as saídas desligadas, lê as configurações da memória não volátil (NVS) — tempos do sistema, histerese e receita — e restaura o estado antes de iniciar a atuação térmica. [Inicialização](main/main.c)

## Hardware e pinagem

| Componente | Sinal | Ligação no ESP32 |
|---|---|---|
| DS18B20 local | DQ | GPIO13, com pull-up externo de 4,7 kΩ para 3V3. VDD em 3V3 e GND comum |
| RTC do protótipo, módulo HW-084 | SDA / SCL | GPIO5 / GPIO15, com pull-ups para 3V3. Endereço I²C `0x68` |
| Relé de aquecimento, J4 | IN | GPIO26, ativo em nível alto |
| Relé de resfriamento, J5 | IN | GPIO25, ativo em nível alto |
| TFT MAR2406, controlador ILI9341 | LCD_D0 a LCD_D7 | GPIO22, 23, 4, 16, 17, 18, 19 e 21, respectivamente |
| TFT | WR / RS / CS / RST | GPIO14 / GPIO32 / GPIO33 / GPIO27 |
| TFT | RD | 3V3 para operação de escrita |
| Touch resistivo | XP / YM / XM / YP | GPIO22 / GPIO23 / GPIO32 / GPIO33, compartilhados com D0 / D1 / RS / CS |

O driver mantém WR em nível alto durante a leitura do toque, mede os eixos com o ADC1 e devolve os pinos ao display antes da próxima escrita. A calibração e a associação entre os eletrodos e os pinos estão em [Mar2406Config.h](main/Mar2406Config.h). O RTC do protótipo tem marcação DS3231M e o nome usado no log é DS3232M. Confira a alimentação e a ordem dos terminais na revisão física de cada módulo. A lógica dos relés e os pinos do RTC estão em [RelayConfig.h](main/RelayConfig.h) e [RtcConfig.h](main/RtcConfig.h).

### Montagem do protótipo

A proposta de PCB coloca a tela na frente, a eletrônica no verso e os conectores nas bordas. A antena do ESP32 fica junto à borda superior, fora da projeção do display. Confira a folga da tela e a altura do módulo de relés no conjunto placa e caixa. As ligações da tabela descrevem o firmware desta branch.

Para a primeira verificação em bancada, mantenha as cargas desconectadas e observe os indicadores dos módulos. Compare a leitura do DS18B20 com a TFT, verifique se a ausência de fontes válidas de temperatura desliga os dois comandos e observe a contagem de espera antes de uma nova partida do compressor.

## Controle térmico, fallback de sensor e receitas

O DS18B20 é a referência primária de temperatura e fornece uma amostra a cada 2 s por padrão. A cada 500 ms (padrão) o controlador compara a leitura ativa com o alvo. Por padrão, um alvo de 18 °C com diferenciais de 0,50 °C pede aquecimento a 17,50 °C ou menos e refrigeração a 18,50 °C ou mais. Ao atingir o alvo, o aquecimento desliga; a refrigeração também precisa cumprir o tempo mínimo ligada.

Caso a leitura do DS18B20 falhe (inválida, fora da faixa de −5 a 40 °C ou vencida além do tempo de failsafe configurado), o controlador térmico passa automaticamente a utilizar a **temperatura enviada pelo iSpindel como substituto (fallback)**, desde que ela seja válida, esteja dentro da faixa configurada e dentro da janela de validade (`ispindel_stale_s`). Somente quando ambas as fontes de temperatura ficam indisponíveis o firmware entra em falha de sensor e desliga as saídas de aquecimento e refrigeração. [Controle térmico](main/TemperatureControl.c)

| Proteção | Padrão do firmware (ajustável em `SystemTimings`) |
|---|---|
| Tempo mínimo do compressor ligado / desligado | 300 s em cada condição (30 a 3600 s). O bloqueio de partida também vale após reiniciar |
| Troca entre aquecer e resfriar | 30 s com ambas as saídas desligadas (1 a 600 s) |
| Falha no DS18B20 | Alterna automaticamente para a temperatura do iSpindel se válida e recente (validade padrão do DS18B20: 5 s, faixa de −5 a 40 °C) |
| Falha nas duas fontes de temperatura (DS18B20 e iSpindel) | Desliga ambas as saídas imediatamente (`CONTROL_SENSOR_FAULT`) |
| Cancelamento da receita | Desabilita o controle e solicita o desligamento de ambas as saídas |

Uma receita JSON v1 contém de 1 a 16 etapas. Cada etapa define nome, temperatura-alvo (`target_c`), prazo máximo em dias (`max_days`), limite opcional de densidade (`gravity_limit`) e os critérios de avanço selecionados pelo usuário: **tempo** (`use_time`), **densidade** (`use_gravity`) e/ou **temperatura no alvo** (`use_temperature`), combinados pelo modo **OU** (`condition_mode: "any"`) ou **E** (`condition_mode: "all"`). Os critérios de densidade e temperatura exigem leituras consecutivas válidas (3 por padrão, ajustável de 1 a 10). [Lógica de receitas](main/FermentationRecipeLogic.c) · [Exemplo completo](recipes/exemplo.json) · [Esquema JSON](recipes/recipe.schema.json)

Por exemplo, em uma etapa com prazo de 5 dias e limite de densidade SG ≤ 1,020, se o iSpindel registrar três leituras consecutivas dentro desse limite no 4º dia:
- No modo **OU** (`any`), a etapa termina imediatamente no **4º dia**, iniciando a etapa seguinte a partir desse instante.
- No modo **E** (`all`), a etapa só termina no **5º dia**, quando o prazo máximo também é cumprido (desde que a leitura permaneça válida e dentro do limite).

Se faltarem simultaneamente a temperatura (DS18B20 e iSpindel) e a densidade, a receita **permanece na etapa atual** enquanto o tempo continua sendo contado. Caso a falha persista até o fim do prazo máximo da etapa, a receita é **encerrada nessa própria etapa** (`RECIPE_REASON_SENSOR_FAILSAFE`) e desativa o controle térmico — diferentemente da conclusão normal, em que o sistema mantém a temperatura da última etapa (`hold`). Para substituir uma receita em execução, cancele-a primeiro.

A NVS guarda a receita e o progresso no início, nas transições, no cancelamento e a cada 15 minutos de execução (configurável de 60 a 3600 s). Após uma queda de energia, a contagem retoma do último registro salvo e considera apenas o tempo em que o ESP32 esteve ligado. Alterações de histerese, tempos do sistema e rede externa também são persistidas. O RTC fornece a hora local para a tela e os logs. Com rede externa, o ESP32 sincroniza por SNTP e ajusta o RTC para o horário de Brasília (UTC−3). A duração das etapas usa um relógio monotônico independente do RTC.

## Compilar, gravar e configurar

O projeto usa C, ESP-IDF e o alvo `esp32`. O manifesto aceita ESP-IDF ≥ 5.0, e a resolução registrada usa **ESP-IDF 6.0.0 e LVGL 9.3.0**. O gerenciador de componentes resolve também OneWire, DS18B20, cJSON e o cliente MQTT. A tabela de partições reserva espaço para NVS, dados de rádio, a aplicação `factory` e a partição circular `telemetry` (192 KiB) usada como buffer local offline. [Dependências](main/idf_component.yml) · [Configurações padrão](sdkconfig.defaults) · [Partições](partitions.csv)

1. Abra um terminal ESP-IDF na raiz do repositório. Em um clone novo, execute `idf.py set-target esp32`. Em uma instalação já configurada para esse alvo, prossiga direto para `menuconfig` para preservar a configuração local.
2. Execute `idf.py menuconfig` e ajuste os menus abaixo. As senhas reais ficam no `sdkconfig` local, fora do Git.
3. Execute `idf.py build`. Com a placa conectada, use `idf.py -p COM6 flash monitor`, substituindo `COM6` pela porta do ESP32.

| Menu em `menuconfig` | O que configurar |
|---|---|
| Beer Monitor - Wi-Fi and iSpindel | SSID, senha e IP do AP, validade da leitura do iSpindel e suporte à rede externa. Use sub-redes diferentes para AP e roteador |
| Beer Monitor - Temperature control | Alvo inicial, diferenciais, limites de temperatura e tempos iniciais do compressor |
| Beer Monitor - Local recipe interface | Portal cativo e senha da interface. Com o campo vazio, a interface usa a senha do AP |
| Beer Monitor - Fermentation recipe | Início opcional da receita incorporada quando ainda não há execução salva. Desabilitado por padrão |
| Beer Monitor - MQTT broker | Habilitação, URI, identificador e senha MQTT do dispositivo e intervalo de telemetria |
| Beer Monitor - Telegram alerts | Habilitação, token do bot e ID numérico do chat de destino |

## Operação no fermentador

**Portal local.** Conecte o celular ou computador ao AP `BeerMonitor` (nome padrão) e abra a página oferecida pelo portal cativo ou acesse `http://192.168.50.1/`. Entre com a senha local. A página permite:
- buscar redes Wi-Fi de 2,4 GHz disponíveis e salvar credenciais (rede aberta, pessoal ou WPA2-Enterprise);
- ajustar os diferenciais de histerese (0,10 a 5,00 °C);
- ajustar em tempo real os 11 **tempos do sistema** (período de leitura e failsafe do DS18B20, período de controle, tempos mínimos do compressor ligado/desligado, espera na troca aquecer/resfriar, validade do iSpindel, intervalo MQTT, ciclo e salvamento da receita e tempo de desvio para o Telegram);
- importar ou exportar receitas JSON, editar/ordenar etapas, escolher os critérios de avanço (tempo, densidade e/ou temperatura no alvo em modo OU ou E), iniciar, pular etapa e cancelar.

Depois de salvar o Wi-Fi, acompanhe a conexão na TFT. O acesso direto pelo IP funciona mesmo quando o celular não abre o portal automaticamente.

| API local | Finalidade |
|---|---|
| `GET /api/status` | Leituras, fonte de temperatura ativa (`ds18b20`/`ispindel`/`none`), estado do controle, andamento da receita, capacidades e tempos |
| `GET /api/wifi/scan` | Listar redes Wi-Fi 2,4 GHz próximas (SSID, RSSI e tipo de autenticação) |
| `GET /api/recipe` · `POST /api/recipe` | Consultar a receita ou enviar uma para início |
| `POST /api/recipe/cancel` · `POST /api/recipe/skip` | Cancelar ou avançar a etapa indicada pelo campo `step`, contado a partir de 1 |
| `POST /api/settings/hysteresis` · `POST /api/settings/timings` · `POST /api/settings/wifi` | Salvar diferenciais térmicos, tempos do sistema ou credenciais da rede externa |

O servidor atende clientes do AP. A página envia a chave de acesso como bytes UTF-8 codificados em hexadecimal no cabeçalho `X-Local-Key`. As requisições que alteram o estado também exigem a origem HTTP do próprio AP. Para operações de receita enfileiradas, HTTP 202 indica aceitação do pedido. Consulte `/api/status` para acompanhar a execução. [Página embarcada](main/web/index.html) · [API HTTP](main/LocalWebUi.c)

**Tela TFT (consulta).** As setas do touch alternam entre cinco páginas em 320 × 240 pixels apenas para visualização: *Temperatura* mostra DS18B20 (ou indica `(iSp)` quando em fallback do iSpindel), alvo e atuação dos relés; *Receita* mostra a etapa e seu progresso; *Densidade* e *iSpindel* exibem as medições do sensor flutuante; *Sistema* mostra a hora local. O cabeçalho informa a conexão ao Wi-Fi externo. [Interface LVGL](main/DisplayTest.c)

**Entrada do iSpindel.** Configure o transmissor para entrar no AP e enviar `POST /ispindel` na porta 80 com `Content-Type: application/json`. O receptor espera o formato abaixo, com até 511 bytes. `gravity_unit` vale 0 para desconhecida, 1 para SG e 2 para Plato.

```json
{"version":1,"sensor_id":101,"boot_id":7,"sequence":1,"gravity_unit":1,"temperature_c":19.8,"tilt_degrees":42.1,"gravity":1.018,"battery_v":3.94}
```

Uma leitura aceita recebe HTTP 200 com `accepted: true` e os mesmos `sensor_id`, `boot_id` e `sequence`. Reenviar a última leitura idêntica recupera a confirmação sem contar outra amostra. O intervalo de envio é ajustado no transmissor. Configure a validade no ESP32 acima desse intervalo, com margem (o padrão desta branch é **600 s**, ajustável pelo portal). [Receptor HTTP](main/IspindelReceiver.c) · [Validação do JSON](main/BrewJson.c)

## MQTT entre o ESP32 e a VM (Oracle Cloud)

O navegador remoto acessa o painel web. Na máquina virtual hospedada na **Oracle Cloud**, o broker **Eclipse Mosquitto** recebe as mensagens MQTT 3.1.1 do ESP32; o backend em **Node.js/TypeScript** consome a telemetria, grava o histórico no banco **InfluxDB** e o consulta para exibir os gráficos no painel, além de encaminhar comandos ao controlador. Do lado do dispositivo, uma única conexão MQTT 3.1.1 atende os dois sentidos.

A receita e o controle térmico continuam executando no ESP32 quando a Internet cai. Durante quedas de Internet ou indisponibilidade do broker, o firmware grava cada amostra de telemetria com seu `timestamp` (UTC do sistema ou do RTC) em um buffer circular persistente na partição `telemetry` da flash (até 752 amostras garantidas em 192 KiB; em caso de lotação, sobrescreve o setor mais antigo). Quando a conexão MQTT volta, o firmware reenvia as amostras guardadas em ordem cronológica (FIFO) com QoS 1 e só marca cada amostra como enviada após a confirmação do broker (`MQTT_EVENT_PUBLISHED`). Como `partitions.csv` inclui a partição `telemetry`, grave o firmware completo com `idf.py flash` para atualizar a tabela de partições.

### Código e execução do painel remoto

O código do painel remoto e a configuração dos contêineres (Mosquitto, aplicação Node.js/TypeScript e InfluxDB) estão hospedados diretamente na VM da Oracle Cloud, em `/opt/fermentacao/app` (fora deste repositório do firmware). Na implantação utilizada nos ensaios, o serviço do painel executa no contêiner `fermentacao-painel-1` na porta HTTP interna `8090` (iniciado e gerenciado diretamente na VM via Docker / `docker compose up -d` no diretório da aplicação). A consulta `GET /api/recipe?device=fermentador01` serve como ponto de verificação do estado visto pelo painel.

### Conexão e tópicos

Habilite o Wi-Fi externo e o MQTT. Configure a URI do broker, por exemplo `wss://HOST_DA_VM/mqtt` quando o proxy oferece WebSocket nesse caminho, ou `mqtts://HOST_DO_BROKER:8883` quando há um listener TLS nessa porta. Use o endereço e o certificado correspondentes à implantação. O usuário MQTT é o próprio identificador do fermentador (`fermentador01` por padrão) e a senha é a credencial desse dispositivo no Mosquitto.

Após obter conexão externa, o cliente autentica, assina o tópico de comandos com QoS 1 e aguarda a confirmação da assinatura para anunciar o estado. Todos os tópicos abaixo usam o prefixo `cervejaria/v1/fermentadores/<dispositivo>`.

| Sufixo | Quem publica → quem recebe | Conteúdo e entrega |
|---|---|---|
| `/telemetria` | ESP32 → Mosquitto / coletor Node.js (InfluxDB) | Leituras e progresso. QoS 1, sem retenção, a cada 15 s por padrão |
| `/estado/receita` | ESP32 → backend do painel | `kind: state` a cada 3 s, QoS 0. `kind: result` confirma uma solicitação, QoS 1. Ambos sem retenção |
| `/comandos/receita` | Backend do painel → ESP32 | Pedido de operação enviado sem retenção. O firmware descarta comandos retidos |

Na telemetria, `temperatura-local` vem do DS18B20. `densidade` contém `value` e um `context` com unidade e sensor. O iSpindel fornece também `temperatura-ispindel`, `inclinacao` e `bateria`. `temperatura-alvo`, `estado-controle`, `etapa-fermentacao`, `dias-etapa` e `dias-max-etapa` descrevem a atuação e a receita. O firmware omite os grupos cuja fonte está inválida ou vencida. Quando há hora de sistema válida, inclui `timestamp` em UTC.

### Como o painel solicita uma operação

1. O backend lê a última mensagem `kind: state`. Ela contém `session`, `lease` e `revision`, além da receita, etapa, histerese, `timings`, `control_sensor_source`, SSID conectado e indicação `uplink_configurable`.
2. Ao receber uma ação do operador, o backend publica `id` (UUID em minúsculas), `action` e os três campos obtidos do estado. `lease` é a contagem de segundos de funcionamento do ESP32 anunciada por ele. A janela de validade é de 12 s. Cada reconexão MQTT gera uma nova sessão.
3. O ESP32 verifica a sessão, a validade, a revisão e os dados da ação. Comandos retidos, expirados ou com ID repetido podem ser descartados sem resposta. Um comando aceito pelo broker ainda precisa ser processado no dispositivo.
4. O painel correlaciona `kind: result` pelo mesmo `id` e lê `outcome` (`applied` ou `rejected`), `code` e `storage_ok`. No cancelamento bem-sucedido, o ESP32 espera o controlador confirmar as duas saídas desligadas.

| `action` | Dados além do envelope | Efeito |
|---|---|---|
| `start` | `recipe` como objeto JSON v1 | Valida a receita e solicita o início |
| `cancel` | Nenhum | Cancela a execução e desabilita o controle |
| `skip` | `step`, número da etapa atual a partir de 1 | Avança a etapa informada se ela ainda estiver ativa |
| `hysteresis` | `heating_centic` e `cooling_centic`, inteiros de 10 a 500 | Ajusta os diferenciais. O valor 50 equivale a 0,50 °C |
| `timings` | Os 11 campos inteiros de `SystemTimings` | Ajusta em tempo real os tempos de leitura, controle, compressor, failsafe, MQTT, receita e Telegram |
| `wifi` | `ssid`, `password`, `username` e `identity` como texto. Use `""` nos campos não utilizados | Salva a rede externa para reconexão. Requer `wss://` ou `mqtts://` |

Por exemplo, ao clicar em *Pular etapa* durante a etapa 2, o painel envia `action: "skip"` e `step: 2` com os identificadores do estado recente. Se a receita já avançou por densidade, a verificação da etapa e da revisão impede um segundo avanço. [Implementação da comunicação MQTT](main/BrokerMqtt.c)

### Conferir a comunicação

| O que se observa | Como localizar o problema |
|---|---|
| O portal local funciona e o painel remoto não atualiza | Confira o Wi-Fi externo na TFT. No monitor serial, procure `MQTT conectado`. Se faltar, confira URI, acesso da rede ao Mosquitto e credencial do dispositivo |
| Há telemetria, mas o painel não habilita os comandos | Procure `Assinatura confirmada` no monitor e `kind: state` no backend. Confira o mesmo identificador e as permissões de publicar e assinar nos três tópicos |
| O clique no painel fica sem confirmação | Compare o `id` do pedido com o do resultado, confira a idade de `lease`, a sessão e a revisão. Atualize o estado antes de decidir sobre uma nova solicitação |
| O Wi-Fi foi alterado e o fermentador sumiu do painel | A confirmação informa que as credenciais foram salvas. Verifique se o novo SSID alcança a VM ou corrija a rede pelo portal do AP |
| O painel recebe a temperatura local, mas falta densidade | Confira o `POST /ispindel` no AP, a unidade da receita e o tempo desde a última leitura aceita |

## Alertas no Telegram

O ESP32 envia as mensagens diretamente ao Telegram pelo Wi-Fi externo. O envio usa HTTPS com validação de certificado e depende da hora sincronizada pelo SNTP do firmware. O bot inicia desativado e só envia mensagens ao chat configurado.

| Evento | Quando o bot avisa |
|---|---|
| Inicialização | Assim que o ESP32 se conecta e consegue entregar a primeira mensagem ao chat |
| Temperatura fora da faixa | Quando uma medição válida permanece acima de `alvo + diferencial de resfriamento` ou abaixo de `alvo − diferencial de aquecimento` pelo tempo configurado (900 s / 15 min por padrão). O prazo reinicia quando a temperatura volta à faixa, o alvo ou limite muda, ou há espera de proteção |
| Falha no controle térmico | Quando **ambas** as fontes de temperatura (DS18B20 e iSpindel) ficam indisponíveis (`CONTROL_SENSOR_FAULT`, com tolerância de 15 s no boot), em erro de acionamento dos relés, configuração inválida ou travamento da tarefa de controle. Na troca automática para o fallback do iSpindel ainda não há alerta dedicado |
| iSpindel atrasado | Quando não chega uma leitura válida dentro de `ispindel_stale_s` (600 s por padrão). Antes da primeira leitura, conta desde a partida do ESP32 |
| Normalização | Quando a temperatura volta à faixa, a indicação de falha térmica desaparece ou o iSpindel volta a enviar. Desativar o controle encerra o alerta de desvio com uma mensagem específica |

Cada tipo de alerta registra uma ocorrência e sua normalização. Se o Wi-Fi cair, a primeira ocorrência pendente de cada tipo fica na memória até o envio ou até o ESP32 reiniciar. Em caso de falha no envio, a próxima tentativa ocorre após pelo menos 30 s.

### Configurar o bot

1. No Telegram, abra [@BotFather](https://t.me/BotFather), envie `/newbot` e guarde o token. Abra a conversa privada com o bot novo e envie `/start`.
2. No PowerShell, obtenha o ID da conversa. Digite o token somente quando aparecer o prompt. Copie o `id` da conversa `private`.

   ```powershell
   $token = [System.Net.NetworkCredential]::new('', (Read-Host 'Token do bot' -AsSecureString)).Password
   $updates = Invoke-RestMethod -Uri "https://api.telegram.org/bot$token/getUpdates"
   $updates.result | ForEach-Object { $_.message.chat } | Select-Object id, type -Unique
   Remove-Variable token, updates
   ```

3. No terminal ESP-IDF, execute `idf.py menuconfig`. Em **Beer Monitor - Telegram alerts**, habilite **Enable Telegram alerts**, preencha **Bot token from BotFather** e **Numeric destination chat ID** e salve. O token fica no `sdkconfig` local e no firmware compilado. Mantenha ambos privados.
4. Grave com `idf.py -p COMx flash monitor`, usando a porta do ESP32. Conecte o ESP32 a um Wi-Fi externo com Internet. Confirme a mensagem **monitoramento por Telegram iniciado** no chat e `TELEGRAM: Mensagem entregue` no monitor serial.

## Testes realizados em bancada e ensaios futuros

### Testes automatizados e ensaios de bancada realizados

Todos os testes físicos até esta versão foram executados em bancada, em temperatura ambiente e **sem cargas AC de aquecimento ou refrigeração conectadas**:

- **Suítes automatizadas em computador (host):** 10 suítes com 536/536 asserções aprovadas e 10 verificações estáticas (`_Static_assert`), cobrindo controle térmico, receitas JSON v1 (simulação de 20 dias), receptor HTTP/JSON do iSpindel, portal cativo/API web local, RTC, protocolo MQTT e layout da partição `telemetry`.
- **Controle térmico, relés e TFT em bancada:** verificação da leitura do DS18B20 na TFT, alteração de alvo, acionamento dos LEDs dos relés, espera de proteção de 300 s no boot, corte em falha sem sensores válidos e navegação estável pelas 5 páginas de consulta via touch.
- **Portal local, MQTT (Mosquitto + InfluxDB) e buffer offline:** validação do portal cativo em `192.168.50.1`, autenticação `X-Local-Key`, busca Wi-Fi, configuração de receitas/histerese/tempos, envio de telemetria (15 s) e estado (3 s) para a VM na Oracle Cloud, comandos remotos (`start`, `skip`, `cancel`) com confirmação `kind: result` e corte/retorno da Internet comprovando retenção em flash e reenvio FIFO em QoS 1.
- **Alertas no Telegram:** validação em bancada ajustando o tempo de desvio contínuo para 30 s e mantendo o DS18B20 fora da faixa em torno da temperatura-alvo, além da conferência dos avisos de inicialização, falha sem sensores ativos, ausência do iSpindel e recuperação.

### Ensaios futuros e continuidade do projeto

- **Fermentação completa com mosto real:** acompanhar um lote real por vários dias em câmara frigorífica energizada, avaliando a variação da temperatura do mosto frente ao valor programado e a frequência de acionamento do compressor.
- **Comparação das sondas e refinamento de falhas:** comparar as leituras do DS18B20 e do iSpindel nas mesmas condições, adicionar alerta no Telegram já na troca automática para o sensor de fallback e avaliar três tentativas espaçadas de leitura para confirmar falha sem atrasar a proteção térmica.
- **Evoluções de hardware e software:** revisar a PCB para versão compacta SMD, montar o segundo relé, corrigir os glifos ausentes na fonte LVGL da tela TFT, adicionar caixa fechada resistente à umidade e suporte a atualização OTA.

## Mapa do código

| Área | Arquivos |
|---|---|
| Inicialização, componentes e opções de compilação | [main.c](main/main.c), [CMakeLists.txt](main/CMakeLists.txt), [Kconfig.projbuild](main/Kconfig.projbuild), [SystemTimings.c](main/SystemTimings.c) |
| Wi-Fi, portal e DNS local | [WifiStation.c](main/WifiStation.c), [CaptivePortal.c](main/CaptivePortal.c), [CaptiveDns.c](main/CaptiveDns.c) |
| Sensores e logs seriais | [LocalTemperature.c](main/LocalTemperature.c), [IspindelReceiver.c](main/IspindelReceiver.c), [BrewProtocol.h](main/BrewProtocol.h), [BrewJson.c](main/BrewJson.c), [TelemetryLogger.c](main/TelemetryLogger.c) |
| Controle e proteção dos atuadores | [TemperatureControl.c](main/TemperatureControl.c), [TemperatureControlLogic.c](main/TemperatureControlLogic.c) |
| Receita, persistência, transições e validação | [FermentationRecipe.c](main/FermentationRecipe.c), [FermentationRecipeLogic.c](main/FermentationRecipeLogic.c), [FermentationRecipeJson.c](main/FermentationRecipeJson.c) |
| Relógio, TFT e toque | [RtcClock.c](main/RtcClock.c), [DisplayTest.c](main/DisplayTest.c), [Mar2406Display.c](main/Mar2406Display.c), [Mar2406Touch.c](main/Mar2406Touch.c) |
| Interfaces de operação e buffer offline | [LocalWebUi.c](main/LocalWebUi.c), [index.html](main/web/index.html), [BrokerMqtt.c](main/BrokerMqtt.c), [TelemetryBuffer.c](main/TelemetryBuffer.c), [TelemetryBufferLogic.c](main/TelemetryBufferLogic.c) |
| Alertas no Telegram | [TelegramAlerts.c](main/TelegramAlerts.c) |

## Uso de inteligência artificial generativa

Usamos ChatGPT (OpenAI, modelo [especificar o modelo utilizado, por exemplo, GPT-4o]) para organizar a documentação, estruturar tabelas e revisar a escrita. Conferimos todas as descrições — incluindo o controle de temperatura, o fallback de sensor e o protocolo MQTT — diretamente com o firmware publicado e os registros dos ensaios.

## Licença

O firmware e o portal local desenvolvidos pela equipe estão sob a [licença MIT](LICENSE). As bibliotecas de terceiros mantêm suas próprias licenças.