#ifndef PECM30_SPEECH_MEDIA_PROTOCOL_H
#define PECM30_SPEECH_MEDIA_PROTOCOL_H

#define PECM30_MEDIA_GATE_NAME "org.pecm30.SpeechMediaGate1"
#define PECM30_MEDIA_GATE_PATH "/org/pecm30/SpeechMediaGate1"
#define PECM30_MEDIA_GATE_INTERFACE "org.pecm30.SpeechMediaGate1"
#define PECM30_MEDIA_GATE_POLICY "pecm30-alsa-0.5.19-media-gate-v1"
#define PECM30_MEDIA_GATE_CARD_ID "mt6853mt6359"
#define PECM30_MEDIA_GATE_DIRECTORY "/var/lib/pecm30-speech-media"
#define PECM30_MEDIA_GATE_PROTOCOL 1U
#define PECM30_MEDIA_GATE_XML "<node><interface name='org.pecm30.SpeechMediaGate1'>" \
    "<method name='GetStatus'><arg name='status' type='a{sv}' direction='out'/></method>" \
    "<signal name='BindingChanged'/></interface></node>"

#endif
