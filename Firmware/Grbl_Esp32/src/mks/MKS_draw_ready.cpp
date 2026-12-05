#include "MKS_draw_ready.h"

#ifdef ENABLE_WIFI
#include "MKS_draw_wifi.h"
#include <WiFi.h>
#endif

MKS_PAGE_READY ready_src;
lv_style_t bkl_color;    // main

static void disp_imgbtn(void);
static void disp_label(void);
static void disp_img(void);

static void event_handler(lv_obj_t* obj, lv_event_t event) {
    if (event != LV_EVENT_RELEASED && event != LV_EVENT_PRESS_LOST) {
        return;
    }

    const bool control = obj == ready_src.ready_imgbtn_Control;
    const bool sculpture = obj == ready_src.ready_imgbtn_Sculpture;
    mks_ui_page.mks_ui_page = MKS_UI_PAGE_LOADING;
    mks_lv_clean_ui();

    // Os botoes abrem as paginas existentes. O movimento continua na pagina Controle.
    if (control) {
        mks_draw_move();
    } else if (sculpture) {
        file_popup_select_flag = false;
        mks_draw_craving();
    } else {
        mks_draw_tool();
    }
}

#ifdef ENABLE_WIFI
static lv_obj_t* lightburnLabel;
static lv_style_t lightburnButtonStyle;

static void open_wifi_settings(lv_obj_t*, lv_event_t event) {
    if (event == LV_EVENT_RELEASED) {
        mks_lv_clean_ui();
        mks_grbl.wifi_back_from = 0;
        mks_draw_wifi();
    }
}

static void update_lightburn_status() {
    IPAddress ip;
    if (WiFi.status() == WL_CONNECTED) {
        ip = WiFi.localIP();
    } else if (WiFi.getMode() & WIFI_AP) {
        ip = WiFi.softAPIP();
    }

    const char* text = "Wi-Fi  |  Configurar rede";
#ifdef ENABLE_TELNET
    char endpoint[48];
    if (ip != IPAddress(0, 0, 0, 0)) {
        // A porta publicada vem do listener ativo, inclusive em placas com 8080 salvo.
        const uint16_t port = WebUI::telnet_server.port();
        if (port != 0) {
            snprintf(endpoint, sizeof(endpoint), "LightBurn  |  %u.%u.%u.%u:%u",
                     ip[0], ip[1], ip[2], ip[3], port);
            text = endpoint;
        } else {
            text = "LightBurn  |  TCP indisponivel";
        }
    }
#endif
    if (strcmp(lv_label_get_text(lightburnLabel), text) != 0) {
        lv_label_set_text(lightburnLabel, text);
    }
}

static void draw_lightburn_bar() {
    // Personalize aqui a cor, a posicao e o tamanho da faixa na tela TS35 (480 x 320).
    lv_style_copy(&lightburnButtonStyle, &mks_global.mks_src_1_style);
    lightburnButtonStyle.body.main_color = LV_COLOR_MAKE(0x1B, 0x37, 0x52);
    lightburnButtonStyle.body.grad_color = lightburnButtonStyle.body.main_color;
    lightburnButtonStyle.body.radius = 8;

    lv_obj_t* button = lv_btn_create(mks_global.mks_src, NULL);
    lv_btn_set_style(button, LV_BTN_STYLE_REL, &lightburnButtonStyle);
    lv_btn_set_style(button, LV_BTN_STYLE_PR, &lightburnButtonStyle);
    lv_btn_set_fit(button, LV_FIT_NONE);
    lv_btn_set_layout(button, LV_LAYOUT_CENTER);
    lv_obj_set_pos(button, 10, 3);
    lv_obj_set_size(button, 460, 35);
    lv_obj_set_event_cb(button, open_wifi_settings);

    lightburnLabel = lv_label_create(button, NULL);
    update_lightburn_status();
}
#endif

lv_obj_t *logo;
uint32_t logo_count = 0;
void mks_draw_logo(void) {
    mks_ui_page.mks_ui_page = MKS_UI_Logo;      
    mks_global.mks_src = lv_obj_create(NULL, NULL);
    mks_global.mks_src = lv_scr_act();
    lv_obj_set_style(mks_global.mks_src ,&mks_global.mks_src_style);
    logo = mks_lvgl_img_set(mks_global.mks_src, logo, &mks_logo, 0 ,0);
}

void mks_draw_ready(void) {

    mks_ui_page.mks_ui_page = MKS_UI_PAGE_LOADING;

    mks_global.mks_src_1 = lv_obj_create(mks_global.mks_src, NULL);
    lv_obj_set_size(mks_global.mks_src_1, READY_src1_x_size, READY_src1_y_size);
    lv_obj_set_pos(mks_global.mks_src_1, READY_src1_x, READY_src1_y);
    lv_obj_set_style(mks_global.mks_src_1 ,&mks_global.mks_src_1_style);

    disp_imgbtn();
    disp_img();
    disp_label();
#ifdef ENABLE_WIFI
    draw_lightburn_bar();
#endif

    mks_ui_page.mks_ui_page = MKS_UI_Ready;
}

static void disp_imgbtn(void) {

    ready_src.ready_imgbtn_Control = lv_imgbtn_creat_mks(mks_global.mks_src_1, ready_src.ready_imgbtn_Control, &png_ctrl_pre, &Control, LV_ALIGN_IN_TOP_LEFT,102, 10, event_handler);
    ready_src.ready_imgbtn_Sculpture = lv_imgbtn_creat_mks(mks_global.mks_src_1, ready_src.ready_imgbtn_Sculpture, &png_file_pre, &Sculpture, LV_ALIGN_IN_TOP_LEFT, 202, 10, event_handler);
    ready_src.ready_imgbtn_Tool = lv_imgbtn_creat_mks(mks_global.mks_src_1, ready_src.ready_imgbtn_Tool, &png_tool_pre, &Tool, LV_ALIGN_IN_TOP_LEFT, 302, 10, event_handler);
}

static void disp_img(void) {

    ready_src.ready_img_wpos = mks_lvgl_img_set_algin(mks_global.mks_src ,ready_src.ready_img_wpos, &png_w_pos, LV_ALIGN_IN_TOP_LEFT, 20, 40);
    ready_src.ready_img_mpos = mks_lvgl_img_set_algin(mks_global.mks_src ,ready_src.ready_img_mpos, &png_m_pos, LV_ALIGN_IN_TOP_LEFT, 250, 40);
}


static void disp_label(void) {

    label_for_imgbtn_name(mks_global.mks_src_1, ready_src.ready_label_Control, ready_src.ready_imgbtn_Control, 0, 0, mc_language.control);
    label_for_imgbtn_name(mks_global.mks_src_1, ready_src.ready_label_Sculpture, ready_src.ready_imgbtn_Sculpture, 0, 0, mc_language.sculpture);
    label_for_imgbtn_name(mks_global.mks_src_1, ready_src.ready_label_Tool, ready_src.ready_imgbtn_Tool, 0, 0, mc_language.tool);

    label_for_text(mks_global.mks_src, ready_src.ready_label_mpos, ready_src.ready_img_mpos, 0, 0, LV_ALIGN_OUT_RIGHT_MID, mc_language.Mpos);
    label_for_text(mks_global.mks_src, ready_src.ready_label_wpos, ready_src.ready_img_wpos, 0, 0, LV_ALIGN_OUT_RIGHT_MID, mc_language.Wpos);


    ready_src.ready_label_xpos = label_for_text(mks_global.mks_src,   ready_src.ready_label_xpos, NULL , 40, 86,  LV_ALIGN_IN_TOP_LEFT, "X:0");
    ready_src.ready_label_ypos = label_for_text(mks_global.mks_src,   ready_src.ready_label_ypos, NULL , 40, 126, LV_ALIGN_IN_TOP_LEFT, "Y:0");
    ready_src.ready_label_zpos = label_for_text(mks_global.mks_src,   ready_src.ready_label_zpos, NULL , 40, 166, LV_ALIGN_IN_TOP_LEFT, "Z:0");

    ready_src.ready_label_m_xpos = label_for_text(mks_global.mks_src,   ready_src.ready_label_m_xpos, NULL , 280, 86,  LV_ALIGN_IN_TOP_LEFT, "X:0");
    ready_src.ready_label_m_ypos = label_for_text(mks_global.mks_src,   ready_src.ready_label_m_ypos, NULL , 280, 126, LV_ALIGN_IN_TOP_LEFT, "Y:0");
    ready_src.ready_label_m_zpos = label_for_text(mks_global.mks_src,   ready_src.ready_label_m_zpos, NULL , 280, 166, LV_ALIGN_IN_TOP_LEFT, "Z:0");
}

char xpos_str[50] = "X:0.0";
char ypos_str[50] = "Y:0.0";
char zpos_str[50] = "Z:0.0";

char m_xpos_str[50] = "X:0.0";
char m_ypos_str[50] = "Y:0.0";
char m_zpos_str[50] = "Z:0.0";

void ready_data_updata(void) {

    static uint8_t wifi_ref_count = 0;
    static float mks_print_position[MAX_N_AXIS];
    float* print_position = system_get_mpos();

    sprintf(xpos_str, "X:%.1f", print_position[0]);
    sprintf(ypos_str, "Y:%.1f", print_position[1]);
    sprintf(zpos_str, "Z:%.1f", print_position[2]);

    lv_label_set_static_text(ready_src.ready_label_m_xpos, xpos_str);
    lv_label_set_static_text(ready_src.ready_label_m_ypos, ypos_str);
    lv_label_set_static_text(ready_src.ready_label_m_zpos, zpos_str);

    mpos_to_wpos(print_position);
    sprintf(m_xpos_str, "X:%.1f", print_position[0]);
    sprintf(m_ypos_str, "Y:%.1f", print_position[1]);
    sprintf(m_zpos_str, "Z:%.1f", print_position[2]);

    lv_label_set_static_text(ready_src.ready_label_xpos, m_xpos_str);
    lv_label_set_static_text(ready_src.ready_label_ypos, m_ypos_str);
    lv_label_set_static_text(ready_src.ready_label_zpos, m_zpos_str);
    
#ifdef ENABLE_WIFI
    update_lightburn_status();
#endif
}




