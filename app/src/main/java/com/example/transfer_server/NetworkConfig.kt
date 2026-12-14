package com.example.transfer_server

import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.setValue

object NetworkConfig {
    var LOCAL_IP by mutableStateOf("")
    var TS_IP by mutableStateOf("")
    var SERVER_IP by mutableStateOf("")
    var QUIC_PORT by mutableStateOf("4433")
    var AUTH_PORT by mutableStateOf("5555")
    var KCP_PORT by mutableStateOf("6666")

    var QUIC_USER by mutableStateOf("")
    var QUIC_PASS by mutableStateOf("")
    var ROOT_PATH by mutableStateOf("/")

    var QUIC_MTU by mutableStateOf(1280)
    var SESSION_TIMEOUT_SECONDS by mutableStateOf(120)
    var SNI_DOMAIN = ""
    var MASTER_SYM_KEY = ""
    var HW_ID = ""

    var KCP_NODELAY by mutableStateOf(1)
    var KCP_INTERVAL by mutableStateOf(30)
    var KCP_RESEND by mutableStateOf(0)
    var KCP_NC by mutableStateOf(0)
    var KCP_SND_WND by mutableStateOf(4096)
    var KCP_RCV_WND by mutableStateOf(4096)
}
