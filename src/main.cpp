#define NOMINMAX
#include <windows.h>

#include <iostream>
#include <vector>
#include <cmath>
#include <algorithm>
#include <thread>
#include <chrono>

#include <opencv2/opencv.hpp>
#include <opencv2/core.hpp>
#include <opencv2/imgproc.hpp>

#include "imgui.h"
#include "imgui_impl_glfw.h"
#include "imgui_impl_opengl3.h"
#include <GLFW/glfw3.h>

#define BAUDRATE 9600
#define kernelSize 6
#define contraste 10
#define tamMinimo 600
#define ruido 10
#define Limiar 200
#define tempoTela 1000
#define DIST_MAX_AGRUPAMENTO 20.0 // Distância máxima (em px) para unir fragmentos do mesmo vidro sem puxar a esteira toda
#define DENSIDADE_MINIMA 0.22     // Fração mínima de pixels brancos dentro da caixa
#define FRAMES_DEBOUNCE_SAIDA 4   // Quadros consecutivos sem peça para confirmar saída

// Região de Interesse (ROI) restrita à faixa útil da esteira (ajuste fino conforme posição da câmera 640x480)
#define ROI_X 40
#define ROI_Y 95
#define ROI_W 560
#define ROI_H 240

// Limiar de brilho real do objeto sobre o backlight 24V (0 a 255):
// Objetos opacos bloqueiam o backlight (brilho baixo, ex.: < 110); vidro deixa passar luz (brilho alto)
#define LIMIAR_BRILHO_VIDRO 110.0

HANDLE hSerial = INVALID_HANDLE_VALUE;

using namespace std;
using namespace cv;
using namespace ImGui;

// Inicia a comunicação serial com a porta especificada e configura os parâmetros de comunicação
bool InicializarSerial(const char* portaCOM, int baudRate) {
    hSerial = CreateFileA(portaCOM, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);

    if (hSerial == INVALID_HANDLE_VALUE) {
        return false;
    }

    DCB dcbSerialParams = { 0 };
    dcbSerialParams.DCBlength = sizeof(dcbSerialParams);

    if (!GetCommState(hSerial, &dcbSerialParams)) {
        CloseHandle(hSerial);
        hSerial = INVALID_HANDLE_VALUE;
        return false;
    }

    dcbSerialParams.BaudRate = baudRate;
    dcbSerialParams.ByteSize = 8;
    dcbSerialParams.StopBits = ONESTOPBIT;
    dcbSerialParams.Parity = NOPARITY;

    if (!SetCommState(hSerial, &dcbSerialParams)) {
        CloseHandle(hSerial);
        hSerial = INVALID_HANDLE_VALUE;
        return false;
    }

    COMMTIMEOUTS timeouts = { 0 };
    timeouts.ReadIntervalTimeout = 50;
    timeouts.ReadTotalTimeoutConstant = 50;
    timeouts.ReadTotalTimeoutMultiplier = 10;
    timeouts.WriteTotalTimeoutConstant = 50;
    timeouts.WriteTotalTimeoutMultiplier = 10;

    if (!SetCommTimeouts(hSerial, &timeouts)) {
        CloseHandle(hSerial);
        hSerial = INVALID_HANDLE_VALUE;
        return false;
    }

    return true;
}

// Comando Serial
void EnviarComandoSerial(char comando) {
    if (hSerial != INVALID_HANDLE_VALUE) {
        DWORD bytesEscritos;
        if (!WriteFile(hSerial, &comando, 1, &bytesEscritos, NULL)) {
            cerr << "Erro ao enviar comando serial: " << comando << endl;
        }
    }
}

// Inicialização da janela
GLFWwindow* StartWindow(int width, int height, const char* Esteira) {
    if (!glfwInit()) {
        cerr << "Falha ao inicializar GLFW" << endl;
        return nullptr;
    }

    glfwWindowHint(GLFW_CONTEXT_VERSION_MAJOR, 3);
    glfwWindowHint(GLFW_CONTEXT_VERSION_MINOR, 3);
    glfwWindowHint(GLFW_OPENGL_PROFILE, GLFW_OPENGL_CORE_PROFILE);
    glfwWindowHint(GLFW_MAXIMIZED, GLFW_TRUE);

    GLFWwindow* window = glfwCreateWindow(width, height, Esteira, nullptr, nullptr);
    if (!window) {
        cerr << "Falha ao criar a janela GLFW" << endl;
        glfwTerminate();
        return nullptr;
    }

    glfwMakeContextCurrent(window);
    glfwSwapInterval(1); // Habilita V-Sync

    return window;
}

// Inicialização do Contexto do ImGui
void startImGui(GLFWwindow* window) {
    IMGUI_CHECKVERSION();
    CreateContext();
    ImGuiIO& io = GetIO();
    (void)io;

    StyleColorsDark();
    GetStyle().WindowTitleAlign = ImVec2(0.5f, 0.5f);

    ImGui_ImplGlfw_InitForOpenGL(window, true);
    ImGui_ImplOpenGL3_Init("#version 330");
}

// Função para centralizar o texto
void TextoCentralizado(const char* texto) {
    float larguraJanela = ImGui::GetWindowWidth();
    float larguraTexto = ImGui::CalcTextSize(texto).x;
    ImGui::SetCursorPosX((larguraJanela - larguraTexto) * 0.5f);
    ImGui::Text("%s", texto);
}

// Função para centralizar o texto colorido
void TextoColoridoCentralizado(ImVec4 cor, const char* texto) {
    float larguraJanela = ImGui::GetWindowWidth();
    float larguraTexto = ImGui::CalcTextSize(texto).x;
    ImGui::SetCursorPosX((larguraJanela - larguraTexto) * 0.5f);
    ImGui::TextColored(cor, "%s", texto);
}

// Estados
enum Estados {
    PREPARACAO,
    CAMERAON,
    LUZON,
    ESTEIRAOFF,
    SEMPECA,
    PECAIDENTIFICADA,
    VIDRO,
    DESCARTE,
    ERRO
};

// Auxiliar para ter o texto do estado
const char* status(Estados estado) {
    switch (estado) {
        case PREPARACAO:       return "PREPARACAO";
        case CAMERAON:         return "CAMERAON";
        case LUZON:            return "LUZON";
        case ESTEIRAOFF:       return "ESTEIRAOFF";
        case SEMPECA:          return "SEMPECA";
        case PECAIDENTIFICADA: return "PECAIDENTIFICADA";
        case VIDRO:            return "VIDRO";
        case DESCARTE:         return "DESCARTE";
        case ERRO:             return "ERRO";
        default:               return "DESCONHECIDO";
    }
}

void Visao(Estados& _estado, Estados& _estadoAnterior, bool& estadoCamera, bool& estadoLuz, bool& estadoEsteira,
           Mat& frame, Mat& frameReferencia, Mat& frameDiff, Mat& frameThresh, Mat& frameMorph,
           int& numContornos, int& total_V, int& total_O, int& framesSemPeca, bool& Referencia) {

    bool pecadetectada = false;
    int tipo = 0; // 0 - nada; 1 - vidro; 2 - descarte

    if (estadoEsteira && !frame.empty() && !frameReferencia.empty()) {
        // Garante que a ROI esteja dentro dos limites do frame atual
        cv::Rect roiEsteira(ROI_X, ROI_Y, ROI_W, ROI_H);
        roiEsteira &= cv::Rect(0, 0, frame.cols, frame.rows);

        // Desenha o limite da zona de inspeção (ROI) em azul discreto para referência visual
        cv::rectangle(frame, roiEsteira, cv::Scalar(255, 180, 0), 1);

        cv::Mat grayAtualFull, grayRefFull;
        cv::cvtColor(frame, grayAtualFull, cv::COLOR_BGR2GRAY);
        cv::cvtColor(frameReferencia, grayRefFull, cv::COLOR_BGR2GRAY);

        cv::GaussianBlur(grayAtualFull, grayAtualFull, cv::Size(5, 5), 0);
        cv::GaussianBlur(grayRefFull, grayRefFull, cv::Size(5, 5), 0);

        // Recorta apenas a faixa útil da esteira para eliminar ruídos externos e bordas estruturais
        cv::Mat grayAtual = grayAtualFull(roiEsteira);
        cv::Mat grayRef = grayRefFull(roiEsteira);

        // 3. Diferença Absoluta com ganho moderado (evita amplificar sombras dos gomos da esteira)
        cv::Mat diffRoi, threshRoi, morphRoi;
        cv::absdiff(grayRef, grayAtual, diffRoi);
        cv::addWeighted(diffRoi, 1.6, diffRoi, 0, 0, diffRoi);

        // 4. Limiarização
        cv::threshold(diffRoi, threshRoi, Limiar, 255, cv::THRESH_BINARY);

        // 5. Fechamento Morfológico moderado (une bordas do vidro sem fundir gomos vizinhos)
        cv::Mat kernel = cv::getStructuringElement(cv::MORPH_RECT, cv::Size(kernelSize, kernelSize));
        cv::morphologyEx(threshRoi, morphRoi, cv::MORPH_CLOSE, kernel);

        // Atualiza as matrizes de debug no tamanho completo para exibição no ImGui
        frameDiff = cv::Mat::zeros(frame.size(), CV_8UC1);
        frameThresh = cv::Mat::zeros(frame.size(), CV_8UC1);
        frameMorph = cv::Mat::zeros(frame.size(), CV_8UC1);
        diffRoi.copyTo(frameDiff(roiEsteira));
        threshRoi.copyTo(frameThresh(roiEsteira));
        morphRoi.copyTo(frameMorph(roiEsteira));

        // 6. Encontra os contornos dentro da ROI
        std::vector<std::vector<cv::Point>> contornos;
        cv::findContours(morphRoi, contornos, cv::RETR_EXTERNAL, cv::CHAIN_APPROX_SIMPLE);

        // Filtra contornos microscópicos antes de agrupar (cálculo manual sem cv::boundingRect)
        std::vector<cv::Rect> caixasCandidatas;
        for (size_t i = 0; i < contornos.size(); i++) {
            if (contornos[i].size() > 5) {
                int cMinX = contornos[i][0].x;
                int cMaxX = contornos[i][0].x;
                int cMinY = contornos[i][0].y;
                int cMaxY = contornos[i][0].y;

                for (size_t k = 1; k < contornos[i].size(); k++) {
                    const cv::Point& pt = contornos[i][k];
                    if (pt.x < cMinX) cMinX = pt.x;
                    if (pt.x > cMaxX) cMaxX = pt.x;
                    if (pt.y < cMinY) cMinY = pt.y;
                    if (pt.y > cMaxY) cMaxY = pt.y;
                }

                int larguraContorno = cMaxX - cMinX;
                int alturaContorno = cMaxY - cMinY;

                if (larguraContorno > 0 && alturaContorno > 0) {
                    cv::Rect r(cMinX, cMinY, larguraContorno, alturaContorno);
                    if (r.area() >= 80) {
                        caixasCandidatas.push_back(r);
                    }
                }
            }
        }

        // Agrupa apenas fragmentos próximos pertencentes à mesma peça
        std::vector<bool> visitado(caixasCandidatas.size(), false);
        std::vector<cv::Rect> grupos;

        for (size_t i = 0; i < caixasCandidatas.size(); i++) {
            if (visitado[i]) continue;

            visitado[i] = true;
            cv::Rect grupoAtual = caixasCandidatas[i];
            bool expandiu = true;

            while (expandiu) {
                expandiu = false;
                for (size_t j = 0; j < caixasCandidatas.size(); j++) {
                    if (visitado[j]) continue;

                    const cv::Rect& c = caixasCandidatas[j];

                    int dx = 0;
                    if (c.x > grupoAtual.x + grupoAtual.width) dx = c.x - (grupoAtual.x + grupoAtual.width);
                    else if (grupoAtual.x > c.x + c.width) dx = grupoAtual.x - (c.x + c.width);

                    int dy = 0;
                    if (c.y > grupoAtual.y + grupoAtual.height) dy = c.y - (grupoAtual.y + grupoAtual.height);
                    else if (grupoAtual.y > c.y + c.height) dy = grupoAtual.y - (c.y + c.height);

                    double dist = std::sqrt((double)dx * dx + (double)dy * dy);

                    if (dist <= DIST_MAX_AGRUPAMENTO) {
                        int xMin = std::min(grupoAtual.x, c.x);
                        int yMin = std::min(grupoAtual.y, c.y);
                        int xMax = std::max(grupoAtual.x + grupoAtual.width, c.x + c.width);
                        int yMax = std::max(grupoAtual.y + grupoAtual.height, c.y + c.height);
                        grupoAtual = cv::Rect(xMin, yMin, xMax - xMin, yMax - yMin);
                        visitado[j] = true;
                        expandiu = true;
                    }
                }
            }
            grupos.push_back(grupoAtual);
        }

        numContornos = 0;
        tipo = 0;

        for (size_t g = 0; g < grupos.size(); g++) {
            const cv::Rect& boxRoi = grupos[g];
            int areaAprox = boxRoi.width * boxRoi.height;

            // Ignora caixas que ocupam quase a largura inteira da ROI (ruído residual de gomos)
            bool larguraExcessiva = (boxRoi.width > (int)(roiEsteira.width * 0.75));

            if (!larguraExcessiva && areaAprox > tamMinimo && boxRoi.width > 0 && boxRoi.height > 0) {
                float proporcao = (boxRoi.width < boxRoi.height)
                    ? ((float)boxRoi.width / boxRoi.height)
                    : ((float)boxRoi.height / boxRoi.width);

                cv::Mat objMorph = morphRoi(boxRoi);
                double pixelsBrancos = (double)cv::countNonZero(objMorph);
                double densidade = pixelsBrancos / (double)areaAprox;

                // Verifica borda apenas na entrada/saída horizontal da ROI (esquerda/direita)
                bool tocaBordaHorizontal = (boxRoi.x <= 8 || (boxRoi.x + boxRoi.width) >= (roiEsteira.width - 8));
                bool tocaBordaVertical = (boxRoi.y <= 4 || (boxRoi.y + boxRoi.height) >= (roiEsteira.height - 4));
                bool tocaLimiteRoi = (tocaBordaHorizontal || tocaBordaVertical);
                bool retanguloVertical = (boxRoi.height > boxRoi.width);

                // Ignora por completo retângulos verticais que encostam em qualquer limite da ROI
                if (!(retanguloVertical && tocaLimiteRoi) &&
                    proporcao > 0.25f && proporcao < 4.0f && densidade >= DENSIDADE_MINIMA) {

                    numContornos++;
                    pecadetectada = true;

                    // Converte coordenadas locais da ROI para o frame completo
                    cv::Rect boxFrame(boxRoi.x + roiEsteira.x, boxRoi.y + roiEsteira.y,
                                    boxRoi.width, boxRoi.height);

                    if (tocaBordaHorizontal) {
                        // Objeto entrando/saindo nas laterais da zona de inspeção: retângulo amarelo
                        cv::rectangle(frame, boxFrame, cv::Scalar(0, 255, 255), 2);
                    } else {
                        // Calcula o brilho SOMENTE sobre os pixels do objeto (objMorph > 0)
                        cv::Mat objGray = grayAtual(boxRoi);
                        cv::Scalar mediaBrilho = cv::mean(objGray, objMorph);

                        if (mediaBrilho[0] > LIMIAR_BRILHO_VIDRO) {
                            tipo = 1; // Vidro (deixa passar luz do backlight)
                            cv::rectangle(frame, boxFrame, cv::Scalar(0, 255, 0), 2);
                        } else {
                            tipo = 2; // Descarte (opaco bloqueia o backlight)
                            cv::rectangle(frame, boxFrame, cv::Scalar(0, 0, 255), 2);
                        }
                    }
                }
            }
        }

    }

    switch (_estado) {
        case PREPARACAO:
            estadoCamera = false;
            estadoLuz = false;
            estadoEsteira = false;
            break;

        case CAMERAON:
            estadoCamera = true;
            estadoLuz = false;
            estadoEsteira = false;
            break;

        case LUZON:
            estadoCamera = false;
            estadoLuz = true;
            estadoEsteira = false;
            break;

        case ESTEIRAOFF:
            estadoCamera = true;
            estadoLuz = true;
            estadoEsteira = false;
            break;

        case SEMPECA:
            estadoCamera = true;
            estadoLuz = true;
            estadoEsteira = true;

            if (tipo == 1) {
                framesSemPeca = 0;
                EnviarComandoSerial('T'); // Objeto fechado na tela: trava a catraca
                _estado = VIDRO;
                _estadoAnterior = SEMPECA;
                total_V++;
            } else if (tipo == 2) {
                framesSemPeca = 0;
                EnviarComandoSerial('T'); // Objeto fechado na tela: trava a catraca
                total_O++;
                EnviarComandoSerial('D');
                _estado = DESCARTE;
                _estadoAnterior = SEMPECA;
            }
            break;

        case VIDRO:
            if (tipo == 0) {
                framesSemPeca++;
                if (framesSemPeca >= FRAMES_DEBOUNCE_SAIDA) {
                    framesSemPeca = 0;
                    EnviarComandoSerial('V');
                    EnviarComandoSerial('L'); // Objeto saiu da visão: libera próxima peça
                    _estado = SEMPECA;
                    _estadoAnterior = VIDRO;
                }
            } else {
                framesSemPeca = 0;
            }
            break;

        case DESCARTE:
            if (tipo == 0) {
                framesSemPeca++;
                if (framesSemPeca >= FRAMES_DEBOUNCE_SAIDA) {
                    framesSemPeca = 0;
                    EnviarComandoSerial('V');
                    EnviarComandoSerial('L'); // Objeto saiu da visão: libera próxima peça
                    _estado = SEMPECA;
                    _estadoAnterior = DESCARTE;
                }
            } else {
                framesSemPeca = 0;
            }
            break;

        case ERRO:
            EnviarComandoSerial('P'); // Garante que a esteira pare
            EnviarComandoSerial('T'); // Garante que a catraca não libere peças
            break;
    }
}

// Renderização da interface do ImGui
void desenharInterface(Estados& _estado, Estados& _estadoAnterior, GLuint textCamera, GLuint textReferencia,
                       GLuint textDiff, GLuint textThresh, GLuint textMorph, int numContornos,
                       bool& estadoEsteira, bool& estadoCamera, bool& estadoCameraAnterior,
                       bool& estadoLuz, double tempo, int& total_V, int& total_O, bool& Referencia, int& framesSemPeca) {

    // Estados
    SetNextWindowPos(ImVec2(1180, 450), ImGuiCond_Once);
    SetNextWindowSize(ImVec2(150, 80), ImGuiCond_Once);
    Begin("Estados:", NULL, ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoCollapse);
    TextColored(ImVec4(0.0f, 1.0f, 1.0f, 1.0f), "%s", status(_estado));
    Separator();
    TextColored(ImVec4(0.7f, 0.7f, 0.7f, 1.0f), "%s", status(_estadoAnterior));
    End();

    // Autores
    SetNextWindowPos(ImVec2(1180, 150), ImGuiCond_Once);
    SetNextWindowSize(ImVec2(150, 120), ImGuiCond_Once);
    Begin("Autores:", NULL, ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoCollapse);
    Separator();
    Text("  João Victor");
    Text("  Paulo Henrique");
    Text("  Theo de Andrade");
    Text("  Vitor Pazetto");
    Separator();
    End();

    // Tempo
    int horas = (int)tempo / 3600;
    int minutos = ((int)tempo % 3600) / 60;
    int segundos = (int)tempo % 60;
    SetNextWindowPos(ImVec2(1180, 10), ImGuiCond_Once);
    SetNextWindowSize(ImVec2(150, 50), ImGuiCond_Once);
    Begin("Tempo de operação", NULL, ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoCollapse);
    char bufferCronometro[64];
    snprintf(bufferCronometro, sizeof(bufferCronometro), "%02d:%02d:%02d", horas, minutos, segundos);
    TextoColoridoCentralizado(ImVec4(0.0f, 1.0f, 0.0f, 1.0f), bufferCronometro);
    End();

    // Câmera ao vivo
    SetNextWindowPos(ImVec2(10, 10), ImGuiCond_Once);
    SetNextWindowSize(ImVec2(750, 530), ImGuiCond_Once);
    Begin("Live camera", NULL, ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoCollapse);

    if (estadoCamera) {
        if (textCamera) {
            SetCursorPosX((750 - 640) * 0.5f);
            Image((void*)(intptr_t)textCamera, ImVec2(640, 480));
        } else {
            SetCursorPosY((530 - 20) * 0.5f);
            TextoCentralizado("Sem sinal de imagem.");
        }
    } else {
        SetCursorPosY((530 - 20) * 0.5f);
        TextoCentralizado("Câmera desligada, aguardando comando.");
    }
    End();

    // Debug do processamento de visão
    SetNextWindowPos(ImVec2(10, 550), ImGuiCond_Once);
    SetNextWindowSize(ImVec2(780, 240), ImGuiCond_Once);
    Begin("Debug do Processamento de Visao");

    if (estadoEsteira && textDiff && textThresh && textMorph) {
        Text("Subtracao (AbsDiff)");
        SameLine(260);
        Text("Limiar (Com Ruido)");
        SameLine(510);
        Text("Morfologia (Limpo)");

        Image((void*)(intptr_t)textDiff, ImVec2(240, 180));
        SameLine(260);
        Image((void*)(intptr_t)textThresh, ImVec2(240, 180));
        SameLine(510);
        Image((void*)(intptr_t)textMorph, ImVec2(240, 180));
    } else {
        SetCursorPosY(100);
        TextoCentralizado("Inicie a esteira para visualizar o processamento.");
    }
    End();

    // Botão de controle da esteira
    ImGuiWindowFlags flagsBotaoE = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoBackground |
                                   ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoCollapse;
    SetNextWindowPos(ImVec2(1180, 70), ImGuiCond_Once);
    SetNextWindowSize(ImVec2(150, 80), ImGuiCond_Once);
    Begin("Interface de Controle da Esteira", NULL, flagsBotaoE);
    PushStyleVar(ImGuiStyleVar_FrameRounding, 25.0f);
    if (estadoEsteira == true) {
        PushStyleColor(ImGuiCol_Button, ImVec4(0.8f, 0.1f, 0.1f, 1.0f));
        PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(1.0f, 0.2f, 0.2f, 1.0f));
        if (Button("STOP", ImVec2(130, 50))) {
            EnviarComandoSerial('P');
            EnviarComandoSerial('T');
            _estadoAnterior = _estado;
            _estado = ESTEIRAOFF;
            estadoCameraAnterior = false;
        }
        PopStyleColor(2);
    } else {
        PushStyleColor(ImGuiCol_Button, ImVec4(0.1f, 0.8f, 0.1f, 1.0f));
        PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.2f, 1.0f, 0.2f, 1.0f));
        if (Button("START", ImVec2(130, 50))) {
            if (_estado == ESTEIRAOFF) {
                Referencia = true;
                EnviarComandoSerial('E');
                EnviarComandoSerial('L');
                _estado = SEMPECA;
                _estadoAnterior = ESTEIRAOFF;
            } else {
                _estadoAnterior = _estado;
                _estado = ERRO;
            }
        }
        PopStyleColor(2);
    }
    PopStyleVar(1);
    End();

    // Botão de controle da câmera
    ImGuiWindowFlags flagsBotaoC = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoBackground |
                                   ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoCollapse;
    SetNextWindowPos(ImVec2(1180, 280), ImGuiCond_Once);
    SetNextWindowSize(ImVec2(150, 80), ImGuiCond_Once);
    Begin("Interface de Controle da Câmera", NULL, flagsBotaoC);
    PushStyleVar(ImGuiStyleVar_FrameRounding, 25.0f);
    if (estadoCamera == true) {
        PushStyleColor(ImGuiCol_Button, ImVec4(0.8f, 0.1f, 0.1f, 1.0f));
        PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(1.0f, 0.2f, 0.2f, 1.0f));
        if (Button("Câmera", ImVec2(130, 50))) {
            if (_estado == ESTEIRAOFF) {
                _estadoAnterior = ESTEIRAOFF;
                _estado = LUZON;
            } else if (_estado == CAMERAON) {
                _estadoAnterior = CAMERAON;
                _estado = PREPARACAO;
            } else {
                _estadoAnterior = _estado;
                _estado = ERRO;
            }
        }
        PopStyleColor(2);
    } else {
        PushStyleColor(ImGuiCol_Button, ImVec4(0.1f, 0.8f, 0.1f, 1.0f));
        PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.2f, 1.0f, 0.2f, 1.0f));
        if (Button("Câmera", ImVec2(130, 50))) {
            if (_estado == PREPARACAO) {
                _estadoAnterior = PREPARACAO;
                _estado = CAMERAON;
            } else if (_estado == LUZON) {
                _estadoAnterior = LUZON;
                _estado = ESTEIRAOFF;
            }
        }
        PopStyleColor(2);
    }
    PopStyleVar(1);
    End();

    // Botão de controle da luz
    ImGuiWindowFlags flagsBotaoL = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoBackground |
                                   ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoCollapse;
    SetNextWindowPos(ImVec2(1180, 360), ImGuiCond_Once);
    SetNextWindowSize(ImVec2(150, 80), ImGuiCond_Once);
    Begin("Interface de Controle da Luz", NULL, flagsBotaoL);
    PushStyleVar(ImGuiStyleVar_FrameRounding, 25.0f);

    if (estadoLuz == true) {
        PushStyleColor(ImGuiCol_Text, ImVec4(0.0f, 0.0f, 0.0f, 1.0f));
        PushStyleColor(ImGuiCol_Button, ImVec4(1.0f, 1.0f, 0.0f, 1.0f));
        PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(1.0f, 1.0f, 0.2f, 1.0f));

        if (Button("Iluminação", ImVec2(130, 50))) {
            EnviarComandoSerial('O');
            if (_estado == ESTEIRAOFF) {
                _estadoAnterior = ESTEIRAOFF;
                _estado = CAMERAON;
            } else if (_estado == LUZON) {
                _estadoAnterior = LUZON;
                _estado = PREPARACAO;
            } else {
                _estadoAnterior = _estado;
                _estado = ERRO;
            }
        }
        PopStyleColor(3);
    } else {
        PushStyleColor(ImGuiCol_Button, ImVec4(0.0f, 0.0f, 0.0f, 1.0f));
        PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.3f, 0.3f, 0.3f, 1.0f));

        if (Button("Iluminação", ImVec2(130, 50))) {
            EnviarComandoSerial('A');
            if (_estado == PREPARACAO) {
                _estadoAnterior = PREPARACAO;
                _estado = LUZON;
            } else if (_estado == CAMERAON) {
                _estadoAnterior = CAMERAON;
                _estado = ESTEIRAOFF;
            }
        }
        PopStyleColor(2);
    }

    PopStyleVar(1);
    End();

    // Referência
    SetNextWindowPos(ImVec2(770, 380), ImGuiCond_Once);
    SetNextWindowSize(ImVec2(400, 160), ImGuiCond_Once);
    Begin("Imagem de Referência", NULL, ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove);
    if (estadoEsteira && textReferencia) {
        SetCursorPosX((400 - 320) * 0.5f);
        Image((void*)(intptr_t)textReferencia, ImVec2(320, 120));
    } else {
        SetCursorPosY((160 - 20) * 0.5f);
        TextoCentralizado("Inicie a esteira para capturar a referência.");
    }
    End();

    // Status da esteira
    SetNextWindowPos(ImVec2(770, 10), ImGuiCond_Once);
    SetNextWindowSize(ImVec2(400, 150), ImGuiCond_Once);
    Begin("Status", NULL, ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove);
    Text("Estado da esteira: %s", estadoEsteira ? "Ligada" : "Desligada");
    Separator();
    Text("Estado da câmera: %s", estadoCamera ? "Ligada" : "Desligada");
    Separator();
    Text("Estado da iluminação: %s", estadoLuz ? "Ligada" : "Desligada");
    Separator();

    if (estadoEsteira == false) {
        Text("Inicie a esteira para iniciar a operação");
    } else {
        if (_estado == SEMPECA) {
            Text("Aguardando Imagem");
        } else if (_estado == VIDRO) {
            Text("Objeto detectado:");
            SameLine();
            TextColored(ImVec4(0.1f, 0.8f, 0.1f, 1.0f), "VIDRO");
        } else if (_estado == DESCARTE) {
            Text("Objeto detectado:");
            SameLine();
            TextColored(ImVec4(0.8f, 0.1f, 0.1f, 1.0f), "DESCARTE");
        }
    }
    End();

    // Contagem de objetos
    SetNextWindowPos(ImVec2(770, 170), ImGuiCond_Once);
    SetNextWindowSize(ImVec2(400, 200), ImGuiCond_Once);
    Begin("Contagem de objetos:", NULL, ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove);
    Text("Número de objetos detectados totais: %d", total_V + total_O);
    Text("Número de objetos detectados em frame: %d", numContornos);
    Separator();
    Text("Número de objetos transparentes detectados: %d", total_V);
    Text("Número de objetos opacos detectados: %d", total_O);
    Separator();
    End();

    // Mensagem de erro
    if (_estado == ERRO) {
        OpenPopup("Erro");
    }

    if (BeginPopupModal("Erro", NULL, ImGuiWindowFlags_AlwaysAutoResize)) {
        if (_estadoAnterior == PREPARACAO) {
            TextoColoridoCentralizado(ImVec4(1.0f, 0.0f, 0.0f, 1.0f), "Para iniciar a esteira, a câmera e a iluminação devem estar ligadas.");
            Spacing();
            SetCursorPosX((GetWindowWidth() - 120) * 0.5f);
            if (Button("OK", ImVec2(120, 0))) {
                _estado = PREPARACAO;
                _estadoAnterior = ERRO;
                CloseCurrentPopup();
            }
        } else if (_estadoAnterior == CAMERAON) {
            TextoColoridoCentralizado(ImVec4(1.0f, 0.0f, 0.0f, 1.0f), "Para iniciar a esteira a iluminação deve estar ligada.");
            Spacing();
            SetCursorPosX((GetWindowWidth() - 120) * 0.5f);
            if (Button("OK", ImVec2(120, 0))) {
                _estado = CAMERAON;
                _estadoAnterior = ERRO;
                CloseCurrentPopup();
            }
        } else if (_estadoAnterior == LUZON) {
            TextoColoridoCentralizado(ImVec4(1.0f, 0.0f, 0.0f, 1.0f), "Para iniciar a esteira a câmera deve estar ligada.");
            Spacing();
            SetCursorPosX((GetWindowWidth() - 120) * 0.5f);
            if (Button("OK", ImVec2(120, 0))) {
                _estado = LUZON;
                _estadoAnterior = ERRO;
                CloseCurrentPopup();
            }
        } else if (estadoEsteira == true) {
            TextoColoridoCentralizado(ImVec4(1.0f, 0.0f, 0.0f, 1.0f), "Pare a esteira antes de interromper a câmera ou a iluminação.");
            Spacing();
            SetCursorPosX((GetWindowWidth() - 120) * 0.5f);
            if (Button("OK", ImVec2(120, 0))) {
                _estado = _estadoAnterior;
                _estadoAnterior = ERRO;
                CloseCurrentPopup();
            }
        }
        EndPopup();
    }
}

// Limpeza e encerramento do ImGui
void EndOperation(GLFWwindow* window) {
    if (hSerial != INVALID_HANDLE_VALUE && hSerial != NULL) {
        CloseHandle(hSerial);
        hSerial = INVALID_HANDLE_VALUE;
    }

    ImGui_ImplOpenGL3_Shutdown();
    ImGui_ImplGlfw_Shutdown();
    DestroyContext();

    glfwDestroyWindow(window);
    glfwTerminate();
}

// Converte uma imagem de OpenCV (Mat) em uma textura OpenGL (GLuint)
GLuint UpdateGLTexture(GLuint& textureID, const Mat& mat) {
    if (mat.empty()) return 0;

    Mat imagemConvertida;
    if (mat.channels() == 3) {
        cvtColor(mat, imagemConvertida, COLOR_BGR2RGBA);
    } else if (mat.channels() == 1) {
        cvtColor(mat, imagemConvertida, COLOR_GRAY2RGBA);
    } else {
        imagemConvertida = mat.clone();
    }

    if (textureID == 0) {
        glGenTextures(1, &textureID);
        glBindTexture(GL_TEXTURE_2D, textureID);

        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    } else {
        glBindTexture(GL_TEXTURE_2D, textureID);
    }

    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, imagemConvertida.cols, imagemConvertida.rows, 0, GL_RGBA, GL_UNSIGNED_BYTE, imagemConvertida.ptr());

    return textureID;
}

int main() {
    bool estadoCamera = false;
    bool estadoCameraAnterior = false;
    bool estadoLuz = false;
    bool estadoLuzAnterior = false;
    bool estadoEsteira = false;
    bool Referencia = false;

    double tempoOperacao = 0.0;
    double tempoJanela = glfwGetTime();
    int total_V = 0;
    int total_O = 0;
    int numContornos = 0;
    int framesSemPeca = 0;

    Estados _estado = PREPARACAO;
    Estados _estadoAnterior = PREPARACAO;

    GLFWwindow* window = StartWindow(800, 600, "Sistema de filtragem de vidro para reciclagem");
    if (!window) return -1;

    startImGui(window);

    if (!InicializarSerial("COM7", BAUDRATE)) {
        cerr << "Falha ao abrir a porta serial!" << endl;
    }

    VideoCapture cap(0, CAP_DSHOW);
    if (!cap.isOpened()) {
        cerr << "Erro ao abrir a câmera!" << endl;
    }

    GLuint textureCamera = 0;
    GLuint textureReferencia = 0;
    GLuint textureDiff = 0;
    GLuint textureThresh = 0;
    GLuint textureMorph = 0;
    Mat frame, frameReferencia, frameDiff, frameThresh, frameMorph;

    ImVec4 clear_color = ImVec4(0.15f, 0.15f, 0.15f, 1.00f);

    while (!glfwWindowShouldClose(window)) {
        // Marca captura de referência sempre que câmera ou iluminação forem ligadas
        if ((estadoCamera && !estadoCameraAnterior) || (estadoLuz && !estadoLuzAnterior)) {
            Referencia = true;
        }
        estadoCameraAnterior = estadoCamera;
        estadoLuzAnterior = estadoLuz;

        // Captura o frame atual da câmera
        if (estadoCamera && cap.isOpened()) {
            cap >> frame;
        }

        // Atualiza cronômetro enquanto a esteira estiver ativa
        double tempoAtual = glfwGetTime();
        if (estadoEsteira) {
            tempoOperacao += (tempoAtual - tempoJanela);
        }
        tempoJanela = tempoAtual;

        // Captura a referência com câmera e iluminação ativas e esteira parada
        if (Referencia && estadoCamera && estadoLuz && !frame.empty()) {
            frameReferencia = frame.clone();
            UpdateGLTexture(textureReferencia, frameReferencia);
            Referencia = false;
        }

        Visao(_estado, _estadoAnterior, estadoCamera, estadoLuz, estadoEsteira,
              frame, frameReferencia, frameDiff, frameThresh, frameMorph,
              numContornos, total_V, total_O, framesSemPeca, Referencia);

        if (estadoCamera && !frame.empty()) {
            UpdateGLTexture(textureCamera, frame);
        }

        if (estadoEsteira && !frameDiff.empty() && !frameThresh.empty() && !frameMorph.empty()) {
            UpdateGLTexture(textureDiff, frameDiff);
            UpdateGLTexture(textureThresh, frameThresh);
            UpdateGLTexture(textureMorph, frameMorph);
        }

        glfwPollEvents();

        ImGui_ImplOpenGL3_NewFrame();
        ImGui_ImplGlfw_NewFrame();
        NewFrame();

        desenharInterface(_estado, _estadoAnterior, textureCamera, textureReferencia,
                          textureDiff, textureThresh, textureMorph, numContornos,
                          estadoEsteira, estadoCamera, estadoCameraAnterior,
                          estadoLuz, tempoOperacao, total_V, total_O, Referencia, framesSemPeca);

        Render();

        int display_w, display_h;
        glfwGetFramebufferSize(window, &display_w, &display_h);
        glViewport(0, 0, display_w, display_h);
        glClearColor(clear_color.x, clear_color.y, clear_color.z, clear_color.w);
        glClear(GL_COLOR_BUFFER_BIT);

        ImGui_ImplOpenGL3_RenderDrawData(GetDrawData());
        glfwSwapBuffers(window);
    }

    if (cap.isOpened()) cap.release();
    EndOperation(window);

    return 0;
}