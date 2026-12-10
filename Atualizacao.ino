/*
 * ATUALIZAÇÃO DO FIRMWARE PELO NAVEGADOR E DOWNLOAD DO FIRMWARE INSTALADO (/config → Sistema → Manutenção)
 *
 * POST /atualizar: recebe o .bin em pedaços e grava no espaço livre da flash, sem tocar no firmware
 * atual. Só ativa o novo (Update.end) se o arquivo tiver a marca deste chip e desta placa (FW_MARCA,
 * na aba principal); senão descarta e o firmware atual continua. Ao terminar, reinicia.
 * GET /firmware.bin: baixa o firmware que está rodando (o mesmo trecho da flash que o ESP confere no MD5).
 * ESP32: Update.begin(UPDATE_SIZE_UNKNOWN), Update.abort() no lugar de end(false) e, no download, a
 * partição em execução (esp_ota_get_running_partition + esp_partition_read).
 *
 * Aba do sketch EstacaoMeteorologica: a IDE do Arduino junta esta aba ao EstacaoMeteorologica.ino
 * antes de compilar. Globais, tipos, tabelas e protótipos ficam na aba principal.
 */

// ---- ATUALIZAÇÃO DO FIRMWARE PELO NAVEGADOR ---------------------------------------------------

/** Maior .bin que cabe no espaço livre (mesma conta do atualizador do core: tira 4 KB e arredonda). */
uint32_t fwEspacoMax() {
  uint32_t livre = ESP.getFreeSketchSpace();
  if (livre <= 0x1000) return 0;
  return (livre - 0x1000) & 0xFFFFF000;
}

/** MD5 do firmware instalado (calculado uma vez: lê ~700 KB da flash). */
String fwMd5() {
  static String md5;
  if (md5.length() == 0) md5 = ESP.getSketchMD5();
  return md5;
}

/** Valor de um campo da marca ("chip=esp8266|placa=comum|versao=3.13.0"); vazio se não houver. */
String fwCampo(const char* marca, PGM_P nome) {
  String m(marca);
  String k = String(FPSTR(nome)) + '=';
  int i = (m.startsWith(k)) ? 0 : m.indexOf(String('|') + k);
  if (i < 0) return String();
  if (i > 0) i++;                        // pula o '|'
  i += k.length();
  int f = m.indexOf('|', i);
  return f < 0 ? m.substring(i) : m.substring(i, f);
}

/**
 * Procura a marca "@@ESTACAO-FW|...@@" nos bytes que chegam. Os últimos 13 bytes ficam num anel, para
 * achar o começo mesmo quando ele cai entre dois pedaços; depois copia o resto até o "@@" do fim.
 * O começo é comparado com o da própria FW_MARCA (o texto não aparece em outro lugar do firmware).
 */
void fwProcuraMarca(const uint8_t* b, size_t n) {
  for (size_t i = 0; i < n && !fw.marcaFim; i++) {
    uint8_t c = b[i];
    if (fw.capturando) {
      if (c == '@' && fw.marcaLen > 0 && fw.marca[fw.marcaLen - 1] == '@') {   // "@@": fim da marca
        fw.marca[--fw.marcaLen] = 0;
        fw.marcaFim = true;
        fw.capturando = false;
      } else if (c >= 32 && c <= 126 && fw.marcaLen < sizeof(fw.marca) - 1) {
        fw.marca[fw.marcaLen++] = (char)c;
        fw.marca[fw.marcaLen] = 0;
      } else {                           // longo demais ou caractere estranho: não era a marca
        fw.capturando = false;
        fw.marcaLen = 0;
        fw.marca[0] = 0;
      }
      continue;
    }
    fw.anel[fw.anelPos] = c;
    fw.anelPos = (fw.anelPos + 1) % FW_MARCA_PREFIXO;
    if (c != '|') continue;              // o começo da marca termina em '|': só compara nesse caso
    bool igual = true;
    for (uint8_t k = 0; k < FW_MARCA_PREFIXO && igual; k++)
      igual = fw.anel[(fw.anelPos + k) % FW_MARCA_PREFIXO] == pgm_read_byte(&FW_MARCA[k]);
    if (igual) {
      fw.capturando = true;
      fw.marcaLen = 0;
      fw.marca[0] = 0;
    }
  }
}

/**
 * Chamada pelo servidor para cada pedaço do arquivo (POST /atualizar, campo 'bin'). Confere o login e
 * a origem no começo (não dá para responder no meio do arquivo: a resposta vai em handleAtualizarFim).
 */
void handleAtualizarEnvio() {
  HTTPUpload& up = server.upload();
  if (up.status == UPLOAD_FILE_START) {
    memset(&fw, 0, sizeof(fw));
    if (!origemOk() || !logado()) {
      fw.estado = FW_RECUSADO;
      fw.erro = F("o login expirou ou o pedido veio de outro site: recarregue a página");
      return;
    }
    uint32_t max = fwEspacoMax();
    fw.total = (uint32_t)server.arg(F("t")).toInt();
    // Versão do arquivo, que a página já leu da marca: o OLED mostra "atual > nova" desde o começo.
    // Só dígitos e pontos (é texto vindo do navegador); a conferência de verdade é a marca, no fim.
    String v = server.arg(F("v"));
    uint8_t n = 0;
    for (size_t k = 0; k < v.length() && n < sizeof(fw.vNova) - 1; k++)
      if (isDigit(v[k]) || v[k] == '.') fw.vNova[n++] = v[k];
    fw.vNova[n] = 0;
    if (fw.total > max) {
      fw.estado = FW_RECUSADO;
      fw.erro = F("o arquivo é maior que o espaço livre para a atualização");
      return;
    }
    ecoAcorda(10UL * 60UL * 1000UL);    // sem light sleep durante o envio (economia na bateria)
    if (!Update.begin(max)) {
      fw.estado = FW_ERRO;
      fw.updErro = Update.getError();
      return;
    }
    fw.estado = FW_RECEBENDO;
    Serial.println(F("Atualização pelo navegador: recebendo ") + up.filename);
    ligaTela();
    desenhaAtualizacao(0, F("recebendo..."));
  } else if (up.status == UPLOAD_FILE_WRITE) {
    if (fw.estado != FW_RECEBENDO) return;
    fwProcuraMarca(up.buf, up.currentSize);
    if (Update.write(up.buf, up.currentSize) != up.currentSize) {
      fw.estado = FW_ERRO;
      fw.updErro = Update.getError();
      Update.end(false);                 // descarta: o firmware atual continua
      return;
    }
    fw.recebido += up.currentSize;
    uint8_t p = 0;
    if (fw.total) p = (uint8_t)(fw.recebido >= fw.total ? 99 : (uint64_t)fw.recebido * 100 / fw.total);
    if (p >= fw.pctTela + 5) {           // redesenha de 5 em 5% (o OLED é lento)
      fw.pctTela = p;
      desenhaAtualizacao(p, String(p) + F("%  não desligue"));
    }
  } else if (up.status == UPLOAD_FILE_END) {
    if (fw.estado != FW_RECEBENDO) return;
    if (!fw.marcaFim) {
      fw.estado = FW_RECUSADO;
      fw.erro = F("o arquivo não tem a marca da Estação (versão anterior à 3.13.0 ou outro programa)");
      Update.end(false);
      return;
    }
    if (strncmp_P(fw.marca, PSTR(FW_MARCA_DADOS), sizeof(FW_MARCA_DADOS) - 1) != 0) {
      fw.estado = FW_RECUSADO;
      fw.erro = fwCampo(fw.marca, PSTR("chip")).equals(F("esp8266")) ? F("o arquivo é de outra placa")
                                                                    : F("o arquivo é de outro chip");
      Update.end(false);
      return;
    }
    if (!Update.end(true)) {             // grava o fim e confere o arquivo
      fw.estado = FW_ERRO;
      fw.updErro = Update.getError();
      return;
    }
    fw.estado = FW_OK;
  } else if (up.status == UPLOAD_FILE_ABORTED) {
    if (fw.estado == FW_RECEBENDO) Update.end(false);
    fw.estado = FW_ERRO;
    fw.erro = F("o envio foi interrompido");
  }
}

/**
 * Fim do POST /atualizar: responde em JSON para a página ({"ok":true,"v":"3.13.0"} ou
 * {"ok":false,"erro":"..."}). Deu certo: mostra no OLED e reinicia (o core instala ao ligar).
 */
void handleAtualizarFim() {
  server.sendHeader(F("Cache-Control"), F("no-store"));
  if (fw.estado == FW_OK) {
    String v = fwCampo(fw.marca, PSTR("versao"));
    Serial.println(F("Atualização pelo navegador: ok, versão ") + v + F(". Reiniciando..."));
    logEvento(F("Firmware: " FIRMWARE_VERSAO " > ") + v + F(" (navegador)"));
    server.send(200, "application/json", F("{\"ok\":true,\"v\":\"") + jsonEscape(v) + F("\"}"));
    desenhaAtualizacao(100, F("ok, reiniciando..."));
    delay(1000);                         // tempo da resposta chegar ao navegador
    ESP.restart();
    return;
  }
  String e;
  if (fw.estado == FW_PARADO) e = F("nenhum arquivo recebido");
  else if (fw.erro) e = fw.erro;
  else if (fw.updErro == UPDATE_ERROR_MAGIC_BYTE) e = F("não é um firmware do ESP8266");
  else if (fw.updErro == UPDATE_ERROR_FLASH_CONFIG) e = F("o arquivo foi compilado para outro tamanho de flash");
  else if (fw.updErro == UPDATE_ERROR_SPACE) e = F("não há espaço livre suficiente");
  else e = String(F("falha na gravação (erro ")) + String(fw.updErro) + F(")");
  Serial.println(F("Atualização pelo navegador recusada: ") + e);
  if (fw.estado != FW_PARADO) logEvento(String(F("Recusado: firmware, ")) + e);
  if (fw.pctTela > 0 || fw.recebido > 0) {   // o OLED mostrava a barra: avisa que nada mudou
    msgTipo = MSG_TEXTO;
    mostraMensagemTela(F("ATUALIZAÇÃO"), F("não terminou"), F("continua a v" FIRMWARE_VERSAO), TELA_MENSAGEM_MS);
  }
  fw.estado = FW_PARADO;
  server.send(200, "application/json", F("{\"ok\":false,\"erro\":\"") + jsonEscape(e) + F("\"}"));
}

// ---- DOWNLOAD DO FIRMWARE INSTALADO ----------------------------------------------------------

/**
 * GET /firmware.bin (com login): envia o firmware que está rodando, lido da flash em pedaços de 512
 * bytes (o mesmo trecho do MD5 mostrado na página). Serve para guardar a versão ou gravar em outro
 * ESP desta placa. Leva as senhas padrão do EstacaoConfig.h em texto: a página avisa.
 */
void handleBaixarFirmware() {
  if (!exigeLogin()) return;
  ecoAcorda(ECO_ACORDADO_MS);
  uint32_t tam = ESP.getSketchSize();
  server.sendHeader(F("Content-Disposition"), F("attachment; filename=\"estacao-esp8266-" PLACA_ID "-" FIRMWARE_VERSAO ".bin\""));
  server.sendHeader(F("Cache-Control"), F("no-store"));
  server.setContentLength(tam);
  server.send(200, "application/octet-stream", "");
  uint32_t buf[128];                     // 512 bytes alinhados em 4 (exigência do flashRead)
  uint32_t pos = 0;
  while (pos < tam) {
    uint32_t n = tam - pos;
    if (n > sizeof(buf)) n = sizeof(buf);
    if (!ESP.flashRead(pos, buf, (n + 3) & ~3UL)) break;
    if (server.client().write((const uint8_t*)buf, n) != n) break;   // o navegador cancelou
    pos += n;
  }
  logEvento(F("Firmware baixado (") + server.client().remoteIP().toString() + F(")"));
}
