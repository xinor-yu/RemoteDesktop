// client/include/rdp_client/resource.h — resource ids shared by client.rc and the UI code.
//
// Keep this file free of Win32 includes: rc.exe includes it directly from
// client/resources/client.rc via a relative path.
#pragma once

// ---- menus / commands -------------------------------------------------------
#define IDR_MAINMENU 101

#define IDM_FILE_CONNECT 40001
#define IDM_FILE_DISCONNECT 40002
#define IDM_FILE_EXIT 40003
#define IDM_VIEW_REQUEST_CONTROL 40004
#define IDM_HELP_ABOUT 40005
#define IDM_TOOLS_EXEC 40006
#define IDM_TOOLS_DOWNLOAD 40007

// ---- control ids (main window) ---------------------------------------------
#define IDC_STATIC_RELAY_LABEL 1001
#define IDC_EDIT_RELAY_HOST 1002
#define IDC_STATIC_PORT_LABEL 1003
#define IDC_EDIT_RELAY_PORT 1004
#define IDC_STATIC_KEY_LABEL 1005
#define IDC_EDIT_KEY 1006
#define IDC_BTN_CONNECT 1007
#define IDC_BTN_DISCONNECT 1008
#define IDC_BTN_CONTROL 1009
#define IDC_STATIC_STATUS_LABEL 1010
#define IDC_STATIC_STATUS 1011
#define IDC_VIEWER_PANE 1012
#define IDC_LIST_LOG 1013
#define IDC_STATIC_CMD_LABEL 1014
#define IDC_EDIT_CMD 1015
#define IDC_BTN_EXEC 1016
#define IDC_STATIC_URL_LABEL 1017
#define IDC_EDIT_URL 1018
#define IDC_BTN_DOWNLOAD 1019
#define IDC_STATIC_LOG_LABEL 1020

// ---- string table ----------------------------------------------------------
#define IDS_APP_TITLE 1100
#define IDS_LBL_RELAY 1101
#define IDS_LBL_PORT 1102
#define IDS_LBL_KEY 1103
#define IDS_LBL_STATUS 1104
#define IDS_LBL_CMD 1105
#define IDS_LBL_URL 1106
#define IDS_LBL_LOG 1107
#define IDS_BTN_CONNECT 1108
#define IDS_BTN_DISCONNECT 1109
#define IDS_BTN_CONTROL 1110
#define IDS_BTN_EXEC 1111
#define IDS_BTN_DOWNLOAD 1112
#define IDS_MENU_FILE 1113
#define IDS_MENU_CONNECT 1114
#define IDS_MENU_DISCONNECT 1115
#define IDS_MENU_EXIT 1116
#define IDS_MENU_VIEW 1117
#define IDS_MENU_CONTROL 1118
#define IDS_MENU_TOOLS 1119
#define IDS_MENU_EXEC 1120
#define IDS_MENU_DOWNLOAD 1121
#define IDS_MENU_HELP 1122
#define IDS_MENU_ABOUT 1123
#define IDS_STATE_IDLE 1130
#define IDS_STATE_CONNECTING 1131
#define IDS_STATE_WAITING 1132
#define IDS_STATE_MATCHED 1133
#define IDS_STATE_INVITE 1134
#define IDS_STATE_STREAMING 1135
#define IDS_STATE_DISCONNECTED 1136
#define IDS_STATE_ERROR 1137
#define IDS_ABOUT_TEXT 1138
#define IDS_SC_UNAVAILABLE 1139
#define IDS_KEY_INVALID 1140
#define IDS_VIEWER_PANE 1141
