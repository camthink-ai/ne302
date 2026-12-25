import { useState, useEffect } from 'preact/hooks';
import { Label } from '@/components/ui/label';
import { Input } from '@/components/ui/input';
import { Select, SelectContent, SelectItem, SelectTrigger, SelectValue } from '@/components/ui/select';
import { Button } from '@/components/ui/button';
import { Switch } from '@/components/ui/switch';
import { Separator } from '@/components/ui/separator';
import { Tooltip, TooltipContent, TooltipTrigger } from '@/components/tooltip';
import Upload from '@/components/upload';
import { useLingui } from '@lingui/react';
import SvgIcon from '@/components/svg-icon';
import applicationManagement, { type SetMqttConfigReq } from '@/services/api/applicationManagement';
import ApplicationManagementSkeleton from './skeleton';
import { toast } from 'sonner';
import { readCertificateFile } from '@/utils/readFile';
import { Dialog, DialogContent, DialogHeader, DialogTitle, DialogFooter } from '@/components/dialog';
// import { toast } from 'sonner';
import { isValidMqttHost } from '@/utils/verify';

type ProtocolType = 'mqtt' | 'mqtts';
type ErrorType = {
    error: boolean;
    message: string;
}
type Errors = {
    hostname: ErrorType;
    port: ErrorType;
    topicReceive: ErrorType;
    topicReport: ErrorType;
    stateTopic: ErrorType;
    clientId: ErrorType;
    caCert: ErrorType;
    clientCert: ErrorType;
    privateKey: ErrorType;
}
export default function MqttModule() {
    const { i18n } = useLingui();
    const { getMqttConfigReq, setMqttConfigReq, connectMqttReq, disconnectMqttReq } = applicationManagement;

    // const [mqtt, setMqtt] = useState('mqtt');
    const [loading, setLoading] = useState(false);
    const [connectLoading, setConnectLoading] = useState(false);
    const [isPasswordVisible, setIsPasswordVisible] = useState(false);
    const handlePasswordVisible = (e: MouseEvent) => {
        e.preventDefault();
        setIsPasswordVisible(!isPasswordVisible);
    };
    const DEFAULT_ADVANCED = {
        keepalive: 180,
        timeout_ms: 3000,
        state_topic: '',
        effective_state_topic: '',
        remote_cmd_enable: true,
        remote_ota_enable: false,
        presence_enable: false,
        remote_cmd_listen_ms: 0,
        chunk_enable: true,
        chunk_threshold: 1048576,
        chunk_size: 102400,
    };
    const [autoCheck, setAutoCheck] = useState(false);
    const [advancedOpen, setAdvancedOpen] = useState(false);
    const [advDraft, setAdvDraft] = useState({
        state_topic: '',
        remote_cmd_listen_ms: '0',
        chunk_threshold: '1048576',
        chunk_size: '102400',
        keepalive: '180',
        timeout_ms: '3000',
    });
    const [mqttConfig, setMqttConfig] = useState<SetMqttConfigReq>({
        connection: {
            hostname: '',
            port: 0,
            client_id: '',
            protocol_type: 'mqtt' as ProtocolType,
        },
        authentication: {
            username: '',
            password: '',
            ca_cert_path: '',
            client_cert_path: '',
            client_key_path: '',
            ca_data: '',
            client_cert_data: '',
            client_key_data: '',
            sni: false,
        },
        qos: {
            data_receive_qos: 0,
            data_report_qos: 0,
        },
        topics: {
            data_receive_topic: '',
            data_report_topic: '',
        },
        status: {
            connected: false,
            running: false,
            state: 0,
            version: '',
        },
        advanced: { ...DEFAULT_ADVANCED },
    });

    const [errors, setErrors] = useState<Errors>({
        hostname: {
            error: false,
            message: '',
        },
        port: {
            error: false,
            message: '',
        },
        topicReceive: {
            error: false,
            message: '',
        },
        topicReport: {
            error: false,
            message: '',
        },
        stateTopic: {
            error: false,
            message: '',
        },
        clientId: {
            error: false,
            message: '',
        },
        caCert: {
            error: false,
            message: '',
        },
        clientCert: {
            error: false,
            message: '',
        },
        privateKey: {
            error: false,
            message: '',
        },
    });
    
    const validateMqttConfig = (): boolean => {
        let isValid = true;
        const { hostname } = mqttConfig.connection;
        const port = String(mqttConfig.connection.port || '');
        const topicReceive = mqttConfig.topics.data_receive_topic;
        const topicReport = mqttConfig.topics.data_report_topic;
        const isMqtts = mqttConfig.connection.protocol_type === 'mqtts';
        if (!hostname) {
            setErrors(prev => ({ ...prev, hostname: { error: true, message: 'sys.application_management.server_address_placeholder' } }));
            isValid = false;
        } else if (hostname.length <= 0 || hostname.length > 64) {
            setErrors(prev => ({ ...prev, hostname: { error: true, message: 'sys.application_management.server_address_error' } }));
            isValid = false;
        } else if (!isValidMqttHost(hostname)) {
            setErrors(prev => ({ ...prev, hostname: { error: true, message: 'sys.application_management.invalid_url' } }));
            isValid = false;
        } else {
            setErrors(prev => ({ ...prev, hostname: { error: false, message: '' } }));
        }

        if (!port) {
            setErrors(prev => ({ ...prev, port: { error: true, message: 'sys.application_management.port_error' } }));
            isValid = false;
        } else if (parseInt(String(port), 10) < 1 || parseInt(String(port), 10) > 65535) {
            setErrors(prev => ({ ...prev, port: { error: true, message: 'sys.application_management.port_error' } }));
            isValid = false;
        } else {
            setErrors(prev => ({ ...prev, port: { error: false, message: '' } }));
        }

        if (!topicReceive) {
            setErrors(prev => ({ ...prev, topicReceive: { error: true, message: 'sys.application_management.topic_receive_error' } }));
            isValid = false;
        } else if (topicReceive && topicReceive.length > 128) {
            setErrors(prev => ({ ...prev, topicReceive: { error: true, message: 'sys.application_management.topic_receive_error' } }));
            isValid = false;
        } else {
            setErrors(prev => ({ ...prev, topicReceive: { error: false, message: '' } }));
        }

        if (!topicReport) {
            setErrors(prev => ({ ...prev, topicReport: { error: true, message: 'sys.application_management.topic_report_error' } }));
            isValid = false;
        } else if (topicReport && topicReport.length > 128) {
            setErrors(prev => ({ ...prev, topicReport: { error: true, message: 'sys.application_management.topic_report_error' } }));
            isValid = false;
        } else {
            setErrors(prev => ({ ...prev, topicReport: { error: false, message: '' } }));
        }

        const stateTopicVal = advDraft.state_topic.trim();
        if (mqttConfig.advanced?.presence_enable && (stateTopicVal.length >= 128 || /[+#]/.test(stateTopicVal))) {
            setErrors(prev => ({ ...prev, stateTopic: { error: true, message: 'sys.application_management.state_topic_error' } }));
            setAdvancedOpen(true);
            isValid = false;
        } else {
            setErrors(prev => ({ ...prev, stateTopic: { error: false, message: '' } }));
        }

        if (mqttConfig.connection.client_id && mqttConfig.connection.client_id.length > 23) {
            setErrors(prev => ({ ...prev, clientId: { error: true, message: 'sys.application_management.client_id_error' } }));
            isValid = false;
        } else {
            setErrors(prev => ({ ...prev, clientId: { error: false, message: '' } }));
        }

        if (!mqttConfig.authentication.ca_cert_path && isMqtts) {
            setErrors(prev => ({ ...prev, caCert: { error: true, message: 'sys.application_management.ca_cert_error' } }));
            isValid = false;
        } else if (!mqttConfig.authentication.ca_data && isMqtts) {
            setErrors(prev => ({ ...prev, caCert: { error: true, message: 'sys.application_management.ca_cert_data_error' } }));
            isValid = false;
        } else {
            setErrors(prev => ({ ...prev, caCert: { error: false, message: '' } }));
        }

        if (mqttConfig.authentication.client_cert_path && !mqttConfig.authentication.client_cert_data && isMqtts) {
            setErrors(prev => ({ ...prev, clientCert: { error: true, message: 'sys.application_management.client_cert_data_error' } }));
            isValid = false;
        } else {
            setErrors(prev => ({ ...prev, clientCert: { error: false, message: '' } }));
        }

        if (mqttConfig.authentication.client_key_path && !mqttConfig.authentication.client_key_data && isMqtts) {
            setErrors(prev => ({ ...prev, privateKey: { error: true, message: 'sys.application_management.private_key_data_error' } }));
            isValid = false;
        } else {
            setErrors(prev => ({ ...prev, privateKey: { error: false, message: '' } }));
        }
        return isValid;
    }

    useEffect(() => {
        if (autoCheck) {
            validateMqttConfig();
        }
    }, [mqttConfig]);

    const uploadSlot = (
        <>
            <SvgIcon icon="upload" />
            {i18n._('common.upload')}
        </>
    );
    const clampInt = (raw: string, fallback: number, min: number, max: number) => {
        const v = parseInt(raw, 10);
        if (!Number.isFinite(v)) return fallback;
        return Math.min(max, Math.max(min, v));
    };

    const resolveAdvanced = (base = mqttConfig.advanced) => {
        const cur = { ...DEFAULT_ADVANCED, ...(base || {}) };
        const resolved = {
            ...cur,
            remote_cmd_enable: !!cur.remote_cmd_enable,
            remote_ota_enable: !!cur.remote_ota_enable,
            presence_enable: !!cur.presence_enable,
            remote_cmd_listen_ms: clampInt(advDraft.remote_cmd_listen_ms, cur.remote_cmd_listen_ms, 0, 15000),
            chunk_threshold: clampInt(advDraft.chunk_threshold, cur.chunk_threshold, 1024, 2097152),
            chunk_size: clampInt(advDraft.chunk_size, cur.chunk_size, 1024, 524288),
            keepalive: clampInt(advDraft.keepalive, cur.keepalive, 1, 65535),
            timeout_ms: clampInt(advDraft.timeout_ms, cur.timeout_ms, 1, 65535),
            state_topic: advDraft.state_topic.trim(),
        };
        if (!resolved.presence_enable) {
            delete (resolved as any).state_topic;
        }
        delete (resolved as any).effective_state_topic;
        return resolved;
    };

    const syncAdvDraft = (adv: Partial<typeof DEFAULT_ADVANCED>) => {
        setAdvDraft({
            state_topic: adv.state_topic || '',
            remote_cmd_listen_ms: String(adv.remote_cmd_listen_ms ?? DEFAULT_ADVANCED.remote_cmd_listen_ms),
            chunk_threshold: String(adv.chunk_threshold ?? DEFAULT_ADVANCED.chunk_threshold),
            chunk_size: String(adv.chunk_size ?? DEFAULT_ADVANCED.chunk_size),
            keepalive: String(adv.keepalive ?? DEFAULT_ADVANCED.keepalive),
            timeout_ms: String(adv.timeout_ms ?? DEFAULT_ADVANCED.timeout_ms),
        });
    };

    /**
     * @HACK 
     * Handle incomplete certificate initialization
     */
    const dealMqttConfig = (config: SetMqttConfigReq) => {
        config.advanced = { ...DEFAULT_ADVANCED, ...(config.advanced || {}) };
        syncAdvDraft(config.advanced);
        if (!config.authentication.ca_data || !config.authentication.ca_cert_path) {
            config.authentication.ca_data = '';
            config.authentication.ca_cert_path = '';
        }
        if (!config.authentication.client_cert_data || !config.authentication.client_cert_path) {
            config.authentication.client_cert_data = '';
            config.authentication.client_cert_path = '';
        }
        if (!config.authentication.client_key_data || !config.authentication.client_key_path) {
            config.authentication.client_key_data = '';
            config.authentication.client_key_path = '';
        }   
        return config;
    }

    const initMqttConfig = async () => {
        try {
            setLoading(true);
            const res = await getMqttConfigReq();
            setMqttConfig(dealMqttConfig(res.data));
        } catch (error) {
            console.error('initMqttConfig failed', error as Error);
        } finally {
            setLoading(false);
        }
    }
    useEffect(() => {
        initMqttConfig();
    }, []);

    const certAccept = {
        'application/x-x509-ca-cert': ['.crt'],
        'application/x-pkcs12': ['.pfx'],
        'application/x-pkcs7-certificates': ['.p7b'],
        'application/x-pem-file': ['.key', '.pem'],
        'application/x-java-keystore': ['.jks'],
        'application/x-x509-user-cert': ['.der', '.cer'],
    }
    const keyAccept = {
        'application/x-x509-ca-cert': ['.crt'],
        'application/x-pkcs12': ['.pfx'],
        'application/x-pkcs7-certificates': ['.p7b'],
        'application/x-pem-file': ['.key', '.pem'],
        'application/x-java-keystore': ['.jks'],
        'application/x-x509-user-cert': ['.der', '.cer'],
    }
    const handleSaveCaCert = async (file: File) => {
        const data = await readCertificateFile(file);
        if (!data) {
            setErrors(prev => ({ ...prev, caCert: { error: true, message: 'sys.application_management.ca_cert_data_error' } }));
            return;
        }
        setMqttConfig({ ...mqttConfig, authentication: { ...mqttConfig.authentication, ca_data: data, ca_cert_path: file.name } });
    }
    const handleSaveClientCert = async (file: File) => {
        const data = await readCertificateFile(file);
        if (!data) {
            setErrors(prev => ({ ...prev, clientCert: { error: true, message: 'sys.application_management.client_cert_data_error' } }));
            return;
        }
        setMqttConfig({ ...mqttConfig, authentication: { ...mqttConfig.authentication, client_cert_data: data, client_cert_path: file.name } });
    }
    const handleSavePrivateKey = async (file: File) => {
        const data = await readCertificateFile(file);
        if (!data) {
            setErrors(prev => ({ ...prev, privateKey: { error: true, message: 'sys.application_management.private_key_data_error' } }));
            return;
        }
        setMqttConfig({ ...mqttConfig, authentication: { ...mqttConfig.authentication, client_key_data: data, client_key_path: file.name } });
    }

    const buildSubmitParams = () => {
        const adv = resolveAdvanced();
        const auth = { ...mqttConfig.authentication };
        const params: SetMqttConfigReq = {
            ...mqttConfig,
            authentication: auth,
            advanced: adv,
        };
        if (params.connection.protocol_type === 'mqtt') {
            delete (params.authentication as any).ca_data;
            delete (params.authentication as any).ca_cert_path;
            delete (params.authentication as any).client_cert_data;
            delete (params.authentication as any).client_cert_path;
            delete (params.authentication as any).client_key_data;
            delete (params.authentication as any).client_key_path;
        }
        return params;
    };

    const handleSaveMqttConfig = async () => {
        try {
            setAutoCheck(true);
            const isValid = validateMqttConfig();
            if (!isValid) return false;
            const params = buildSubmitParams();
            const saveRes = await setMqttConfigReq(params);
            await initMqttConfig();
            const data = (saveRes as any)?.data?.data || (saveRes as any)?.data || {};
            if (data.reconnect_needed || data.connection_config_changed || data.topic_config_changed) {
                toast.warning(i18n._('sys.application_management.configSavedReconnectNeeded'));
            } else if (data.advanced_hot_changed) {
                toast.success(i18n._('sys.application_management.configSavedHotApply'));
            } else {
                toast.success(i18n._('sys.application_management.configSuccess'));
            }
        } catch (error) {
            console.error('saveMqttConfig failed', error as Error);
            throw error;
        } finally {
            setLoading(false);
            // setAutoCheck(false);
        }
    }
    const connectMqtt = async () => {
        try {
            setConnectLoading(true);

            const isValid = validateMqttConfig();
            if (!isValid) return false;
            const params = buildSubmitParams();
            await setMqttConfigReq(params);
            const res = await connectMqttReq();
            await initMqttConfig();
            if (res.data.connected) {
                toast.success(i18n._('sys.application_management.connectSuccess'));
            } else {
                toast.error(i18n._('sys.application_management.connectTimeout'));
            }
        } catch (error) {
            console.error('connectMqtt failed', error as Error);
        } finally {
            setConnectLoading(false);
            setAutoCheck(false);
        }
    }
    const disconnectMqtt = async () => {
        try {
            setConnectLoading(true);
            await disconnectMqttReq();
            await initMqttConfig();
            toast.success(i18n._('sys.application_management.disconnectSuccess'));
        } catch (error) {
            console.error('disconnectMqtt failed', error as Error);
        } finally {
            setConnectLoading(false);
        }
    }
    const mqttsModule = () => (
        <div>
            <div className="flex flex-col gap-2 bg-gray-100 p-4 rounded-lg mt-4">
                <div className="flex justify-between">
                    <div className="flex items-center gap-2">
                        <Label>{i18n._('sys.application_management.ca_cert')}</Label>
                        <Tooltip>
                            <TooltipTrigger>
                                <SvgIcon icon="info" className="w-4 h-4" />
                            </TooltipTrigger>
                            <TooltipContent className="max-w-80 text-pretty">{i18n._('sys.application_management.ca_cert_tooltip')}</TooltipContent>
                        </Tooltip>
                    </div>
                    <div className="flex items-center gap-2">
                        {mqttConfig.authentication.ca_cert_path ? <p className="text-sm text-text-primary">{mqttConfig.authentication.ca_cert_path}</p>
                            : <p className={`text-sm  ${errors.caCert.error ? 'text-red-500' : 'text-gray-400'}`}>{errors.caCert.error ? i18n._(errors.caCert.message) : i18n._('sys.application_management.ca_cert_placeholder')}</p>}
                        <Upload slot={uploadSlot} type="button" onFileChange={handleSaveCaCert} accept={certAccept} fileType={['.crt']} maxSize={1024 * 10} multiple={false} />
                        <Button variant="outline" onClick={() => setMqttConfig({ ...mqttConfig, authentication: { ...mqttConfig.authentication, ca_data: '', ca_cert_path: '' } })}>{i18n._('common.clear')}</Button>
                    </div>
                </div>
                <Separator />
                <div className="flex justify-between">
                    <Label>{i18n._('sys.application_management.client_cert')}</Label>
                    <div className="flex items-center gap-2">
                        {mqttConfig.authentication.client_cert_path ? <p className="text-sm text-text-primary">{mqttConfig.authentication.client_cert_path}</p>
                            : <p className={`text-sm  ${errors.clientCert.error ? 'text-red-500' : 'text-gray-400'}`}>{errors.clientCert.error ? i18n._(errors.clientCert.message) : i18n._('sys.application_management.client_cert_placeholder')}</p>}
                        <Upload slot={uploadSlot} type="button" onFileChange={handleSaveClientCert} accept={certAccept} fileType={['.crt']} maxSize={1024 * 10} multiple={false} />
                        <Button variant="outline" onClick={() => setMqttConfig({ ...mqttConfig, authentication: { ...mqttConfig.authentication, client_cert_data: '', client_cert_path: '' } })}>{i18n._('common.clear')}</Button>
                    </div>
                </div>
                <Separator />
                <div className="flex justify-between">
                    <Label>{i18n._('sys.application_management.private_key')}</Label>
                    <div className="flex items-center gap-2">
                        {mqttConfig.authentication.client_key_path ? <p className="text-sm text-text-primary">{mqttConfig.authentication.client_key_path}</p>
                            : <p className={`text-sm  ${errors.privateKey.error ? 'text-red-500' : 'text-gray-400'}`}>{errors.privateKey.error ? i18n._(errors.privateKey.message) : i18n._('sys.application_management.private_key_placeholder')}</p>}
                        <Upload slot={uploadSlot} type="button" onFileChange={handleSavePrivateKey} fileType={['.key']} accept={keyAccept} maxSize={1024 * 10} multiple={false} />
                        <Button variant="outline" onClick={() => setMqttConfig({ ...mqttConfig, authentication: { ...mqttConfig.authentication, client_key_data: '', client_key_path: '' } })}>{i18n._('common.clear')}</Button>
                    </div>
                </div>
            </div>
            <div className="flex flex-col gap-2 bg-gray-100 p-4 rounded-lg mt-4">
                <div className="flex justify-between">
                    <Label>{i18n._('sys.application_management.sni')}</Label>
                    <Switch checked={mqttConfig.authentication.sni} onCheckedChange={(e) => setMqttConfig({ ...mqttConfig, authentication: { ...mqttConfig.authentication, sni: e } })} />
                </div>
            </div>
        </div>
    )
    const [confirmDialogOpen, setConfirmDialogOpen] = useState(false);
    const handleProtocolChange = (e: string) => {
        setAutoCheck(false);
        if (mqttConfig.status.connected) {
            setConfirmDialogOpen(true);
            return;
        }
        if (e === 'mqtts') {
            setMqttConfig({ ...mqttConfig, connection: { ...mqttConfig.connection, protocol_type: e as ProtocolType, port: 8883 } });
        } else {
            setMqttConfig({ ...mqttConfig, connection: { ...mqttConfig.connection, protocol_type: e as ProtocolType, port: 1883 } });
        }
    }
    const confirmDisconnectMqtt = async () => {
        await disconnectMqtt();
        getMqttConfigReq().then(res => {
            const newMqttConfig = dealMqttConfig(res.data);
            if (newMqttConfig.connection.protocol_type === 'mqtts') {
                newMqttConfig.connection.protocol_type = 'mqtt' as ProtocolType;
                newMqttConfig.connection.port = 1883;
            } else {
                newMqttConfig.connection.protocol_type = 'mqtts' as ProtocolType;
                newMqttConfig.connection.port = 8883;
            }
            setMqttConfig(newMqttConfig);
        });
        setConfirmDialogOpen(false);
    }
    const cancelConfirmDialog = () => {
        setConfirmDialogOpen(false);
    }
    const comfirmDialog = () => (
        <Dialog open={confirmDialogOpen} onOpenChange={setConfirmDialogOpen}>
            <DialogContent>
                <DialogHeader>
                    <DialogTitle>{i18n._('sys.application_management.confirm_protocol_change')}</DialogTitle>
                </DialogHeader>
                <div className="my-4">
                    <p className="text-text-secondary">{i18n._('sys.application_management.confirm_protocol_change_description')}</p>
                </div>
                <DialogFooter>
                    <Button variant="outline" onClick={() => cancelConfirmDialog()}>{i18n._('common.cancel')}</Button>
                    <Button variant="primary" onClick={() => confirmDisconnectMqtt()}>{i18n._('common.confirm')}</Button>
                </DialogFooter>
            </DialogContent>
        </Dialog>
    )

    return (
        <div>
            {loading ? (
                <ApplicationManagementSkeleton />
            ) : (
                <>
                    <div className="flex flex-col gap-2 mt-4 bg-gray-100 p-4 rounded-lg relative">
                        <div className="flex justify-between">
                            <Label>{i18n._('sys.application_management.protocol')}</Label>
                            <Select value={mqttConfig.connection.protocol_type} onValueChange={(e) => handleProtocolChange(e)}>
                                <SelectTrigger
                                  value={mqttConfig.connection.protocol_type}
                                  className="bg-transparent border-0 !shadow-none !outline-none focus:!outline-none focus:!ring-0 focus:!ring-offset-0 focus:!shadow-none focus:!border-transparent focus-visible:!outline-none focus-visible:!ring-0 focus-visible:!ring-offset-0 text-right"
                                >
                                    <SelectValue />
                                </SelectTrigger>
                                <SelectContent>
                                    <SelectItem value="mqtt">MQTT</SelectItem>
                                    <SelectItem value="mqtts">MQTTS</SelectItem>
                                </SelectContent>
                            </Select>
                        </div>
                        <Separator />
                        <div className="flex justify-between">
                            <Label>{i18n._('sys.application_management.connection_status')}</Label>
                            <div className="flex items-center gap-2">
                                <div className={`w-2 h-2 rounded-full ${mqttConfig.status.connected ? 'bg-green-500' : 'bg-gray-500'}`}></div>
                                <p className={`${mqttConfig.status.connected ? 'text-green-500' : 'text-gray-500'}`}>{i18n._(`common.${mqttConfig.status.connected ? 'connected' : 'disconnected'}`)}</p>
                            </div>
                        </div>
                        <Separator />
                        <div className="flex flex-col gap-1">
                            <div className="flex gap-2 justify-between">
                                <Label className="shrink-0">{i18n._('sys.application_management.server_address')}</Label>
                                <Input
                                  placeholder={i18n._('common.please_enter')}
                                  variant="ghost"
                                  value={mqttConfig.connection.hostname}
                                  onChange={(e) => setMqttConfig({ ...mqttConfig, connection: { ...mqttConfig.connection, hostname: (e.target as HTMLInputElement).value } })}
                                />
                            </div>
                            {errors.hostname.error && <p className="text-red-500 text-sm self-end">{i18n._(errors.hostname.message)}</p>}
                        </div>
                        <Separator />
                        <div className="flex flex-col gap-1">
                            <div className="flex gap-2 justify-between">
                                <Label className="shrink-0">{i18n._('sys.application_management.port')}</Label>

                                <Input
                                  placeholder={i18n._('common.please_enter')}
                                  variant="ghost"
                                  value={mqttConfig.connection.port === 0 ? '' : mqttConfig.connection.port}
                                  onChange={(e) => {
                                        const v = (e.target as HTMLInputElement).value;
                                        setMqttConfig({
                                            ...mqttConfig,
                                            connection: {
                                                ...mqttConfig.connection,
                                                port: (v === '' || !Number(v)) ? 0 : parseInt(v, 10)
                                            }
                                        })
                                    }}
                                />
                            </div>
                            {errors.port.error && <p className="text-red-500 self-end text-sm">{i18n._('sys.application_management.port_error')}</p>}
                        </div>
                        <Separator />
                        <div className="flex flex-col gap-1">
                            <div className="flex gap-2 justify-between">
                                <Label className="shrink-0">{i18n._('sys.application_management.topic_receive')}</Label>
                                <Input
                                  variant="ghost"
                                  placeholder={i18n._('common.please_enter')}
                                  value={mqttConfig.topics.data_receive_topic}
                                  onChange={(e) => setMqttConfig({ ...mqttConfig, topics: { ...mqttConfig.topics, data_receive_topic: (e.target as HTMLInputElement).value } })}
                                />
                            </div>
                            {errors.topicReceive.error && <p className="text-red-500 self-end text-sm">{i18n._('sys.application_management.topic_receive_error')}</p>}
                        </div>
                        <Separator />
                        <div className="flex flex-col gap-1">
                            <div className="flex gap-2 justify-between">
                                <Label className="shrink-0">{i18n._('sys.application_management.topic_report')}</Label>
                                <Input
                                  variant="ghost"
                                  placeholder={i18n._('common.please_enter')}
                                  value={mqttConfig.topics.data_report_topic}
                                  onChange={(e) => setMqttConfig({ ...mqttConfig, topics: { ...mqttConfig.topics, data_report_topic: (e.target as HTMLInputElement).value } })}
                                />
                            </div>
                            {errors.topicReport.error && <p className="text-red-500 self-end text-sm">{i18n._('sys.application_management.topic_report_error')}</p>}
                        </div>
                        <Separator />
                        <div className="flex flex-col gap-1">
                            <div className="flex gap-2 justify-between">
                                <Label className="shrink-0">{i18n._('sys.application_management.client_id')}</Label>
                                <Input
                                  variant="ghost"
                                  placeholder={i18n._('common.please_enter')}
                                  value={mqttConfig.connection.client_id}
                                  onChange={(e) => setMqttConfig({ ...mqttConfig, connection: { ...mqttConfig.connection, client_id: (e.target as HTMLInputElement).value } })}
                                />
                            </div>
                            {errors.clientId.error && <p className="text-red-500 self-end text-sm">{i18n._('sys.application_management.client_id_error')}</p>}

                        </div>
                        <Separator />
                        <div className="flex gap-2 justify-between">
                            <Label>{i18n._('sys.application_management.qos')}</Label>
                            <Select
                              value={String(mqttConfig.qos.data_receive_qos)}
                              onValueChange={(e) => setMqttConfig({ ...mqttConfig, qos: { ...mqttConfig.qos, data_receive_qos: parseInt(e, 10) as 0 | 1 | 2, data_report_qos: parseInt(e, 10) as 0 | 1 | 2 } })}
                            >
                                <SelectTrigger className="bg-transparent border-0 !shadow-none !outline-none focus:!outline-none focus:!ring-0 focus:!ring-offset-0 focus:!shadow-none focus:!border-transparent focus-visible:!outline-none focus-visible:!ring-0 focus-visible:!ring-offset-0 text-right">
                                    <SelectValue />
                                </SelectTrigger>
                                <SelectContent>
                                    <SelectItem value="0">Qos0</SelectItem>
                                    <SelectItem value="1">Qos1</SelectItem>
                                    <SelectItem value="2">Qos2</SelectItem>
                                </SelectContent>
                            </Select>
                        </div>
                        <Separator />
                        <div className="flex gap-2 justify-between">
                            <Label className="shrink-0">{i18n._('sys.application_management.username')}</Label>
                            <Input
                              placeholder={i18n._('common.please_enter')}
                              variant="ghost"
                              value={mqttConfig.authentication.username}
                              onChange={(e) => setMqttConfig({ ...mqttConfig, authentication: { ...mqttConfig.authentication, username: (e.target as HTMLInputElement).value } })}
                            />
                        </div>
                        <Separator />
                        <div className="flex gap-2 justify-between">
                            <Label className="shrink-0">{i18n._('sys.application_management.password')}</Label>
                            <div className="flex flex-1 gap-2 justify-between">
                                <Input
                                  placeholder={i18n._('common.please_enter')}
                                  type={isPasswordVisible ? 'text' : 'password'}
                                  variant="ghost"
                                  value={mqttConfig.authentication.password}
                                  onChange={(e) => setMqttConfig({ ...mqttConfig, authentication: { ...mqttConfig.authentication, password: (e.target as HTMLInputElement).value } })}
                                />
                                <button
                                  type="button"
                                  onClick={handlePasswordVisible}
                                  className="flex items-center bg-transparent pr-4 border-none cursor-pointer disabled:opacity-50"
                                >
                                    {isPasswordVisible ? (
                                        <SvgIcon className="w-4 h-4" icon="visibility" />
                                    ) : (
                                        <SvgIcon className="w-4 h-4" icon="visibility_off" />
                                    )}
                                </button>
                            </div>
                        </div>
                        <Separator />
                        <div className="flex flex-col gap-2">
                            <button
                              type="button"
                              className="flex w-full items-center justify-between text-left py-1 bg-transparent border-none cursor-pointer"
                              onClick={() => setAdvancedOpen(open => !open)}
                            >
                                <Label className="text-sm font-medium text-text-primary cursor-pointer">
                                    {i18n._('sys.application_management.advanced_options')}
                                </Label>
                                <SvgIcon
                                  icon="right"
                                  className={`h-4 w-4 text-gray-500 transition-transform duration-200 ${advancedOpen ? 'rotate-90' : 'rotate-0'}`}
                                />
                            </button>
                            {advancedOpen && (
                                <div className="flex flex-col gap-3 mt-1">
                                    {/* Group 1: Remote Commands & Low Power */}
                                    <div className="bg-white border border-gray-200 rounded-md p-3 flex flex-col gap-2.5">
                                        <div className="flex flex-col gap-0.5">
                                            <span className="text-xs font-semibold text-gray-700">
                                                {i18n._('sys.application_management.adv_remote_group')}
                                            </span>
                                            <p className="text-xs text-gray-500">
                                                {i18n._('sys.application_management.adv_remote_desc')}
                                            </p>
                                        </div>
                                        <Separator />

                                        <div className="flex justify-between items-center gap-3">
                                            <div className="flex flex-col gap-0.5 min-w-0">
                                                <Label className="text-xs font-medium text-text-primary">
                                                    {i18n._('sys.application_management.remote_cmd_enable')}
                                                </Label>
                                                <span className="text-xs text-gray-400">
                                                    {i18n._('sys.application_management.remote_cmd_enable_sub')}
                                                </span>
                                            </div>
                                            <Switch
                                              checked={!!mqttConfig.advanced?.remote_cmd_enable}
                                              onCheckedChange={(checked) => setMqttConfig({
                                                  ...mqttConfig,
                                                  advanced: {
                                                      ...DEFAULT_ADVANCED,
                                                      ...(mqttConfig.advanced || {}),
                                                      remote_cmd_enable: checked,
                                                  },
                                              })}
                                            />
                                        </div>

                                        {!!mqttConfig.advanced?.remote_cmd_enable && (
                                            <div className="flex justify-between items-center gap-3 pt-1">
                                                <div className="flex flex-col gap-0.5 min-w-0">
                                                    <Label className="text-xs text-gray-600">
                                                        {i18n._('sys.application_management.remote_cmd_listen_ms')}
                                                    </Label>
                                                    <span className="text-xs text-gray-400">
                                                        {i18n._('sys.application_management.remote_cmd_listen_ms_sub')}
                                                    </span>
                                                </div>
                                                <Input
                                                  type="number"
                                                  min={0}
                                                  max={15000}
                                                  className="w-28 h-8 text-right shrink-0"
                                                  value={advDraft.remote_cmd_listen_ms}
                                                  onChange={(e) => {
                                                      const raw = (e.target as HTMLInputElement).value.replace(/[^\d]/g, '');
                                                      setAdvDraft(prev => ({ ...prev, remote_cmd_listen_ms: raw }));
                                                  }}
                                                  onBlur={() => {
                                                      const v = clampInt(advDraft.remote_cmd_listen_ms, mqttConfig.advanced?.remote_cmd_listen_ms ?? 0, 0, 15000);
                                                      setAdvDraft(prev => ({ ...prev, remote_cmd_listen_ms: String(v) }));
                                                      setMqttConfig({
                                                          ...mqttConfig,
                                                          advanced: { ...DEFAULT_ADVANCED, ...(mqttConfig.advanced || {}), remote_cmd_listen_ms: v },
                                                      });
                                                  }}
                                                />
                                            </div>
                                        )}

                                        <Separator />

                                        <div className="flex justify-between items-center gap-3">
                                            <div className="flex flex-col gap-0.5 min-w-0">
                                                <Label className="text-xs font-medium text-text-primary">
                                                    {i18n._('sys.application_management.remote_ota_enable')}
                                                </Label>
                                                <span className="text-xs text-gray-400">
                                                    {i18n._('sys.application_management.remote_ota_enable_sub')}
                                                </span>
                                            </div>
                                            <Switch
                                              checked={!!mqttConfig.advanced?.remote_ota_enable}
                                              onCheckedChange={(checked) => setMqttConfig({
                                                  ...mqttConfig,
                                                  advanced: {
                                                      ...DEFAULT_ADVANCED,
                                                      ...(mqttConfig.advanced || {}),
                                                      remote_ota_enable: checked,
                                                  },
                                              })}
                                            />
                                        </div>

                                        <Separator />

                                        <div className="flex justify-between items-center gap-3">
                                            <div className="flex flex-col gap-0.5 min-w-0">
                                                <Label className="text-xs font-medium text-text-primary">
                                                    {i18n._('sys.application_management.presence_enable')}
                                                </Label>
                                                <span className="text-xs text-gray-400">
                                                    {i18n._('sys.application_management.presence_enable_sub')}
                                                </span>
                                            </div>
                                            <Switch
                                              checked={!!mqttConfig.advanced?.presence_enable}
                                              onCheckedChange={(checked) => {
                                                  if (!checked) {
                                                      setErrors(prev => ({ ...prev, stateTopic: { error: false, message: '' } }));
                                                  }
                                                  setMqttConfig({
                                                      ...mqttConfig,
                                                      advanced: {
                                                          ...DEFAULT_ADVANCED,
                                                          ...(mqttConfig.advanced || {}),
                                                          presence_enable: checked,
                                                      },
                                                  });
                                              }}
                                            />
                                        </div>

                                        {!!mqttConfig.advanced?.presence_enable && (
                                            <div className="flex flex-col gap-1 pt-1">
                                                <div className="flex flex-col sm:flex-row sm:justify-between sm:items-center gap-2">
                                                    <Label className="text-xs text-gray-600 shrink-0">
                                                        {i18n._('sys.application_management.state_topic')}
                                                    </Label>
                                                    <Input
                                                      className="w-full sm:w-60 h-8 text-right shrink-0"
                                                      placeholder={mqttConfig.advanced?.effective_state_topic || i18n._('sys.application_management.state_topic_placeholder')}
                                                      value={advDraft.state_topic}
                                                      onChange={(e) => {
                                                          const v = (e.target as HTMLInputElement).value;
                                                          setAdvDraft(prev => ({ ...prev, state_topic: v }));
                                                          setMqttConfig({
                                                              ...mqttConfig,
                                                              advanced: { ...DEFAULT_ADVANCED, ...(mqttConfig.advanced || {}), state_topic: v },
                                                          });
                                                      }}
                                                    />
                                                </div>
                                                {errors.stateTopic.error && (
                                                    <p className="text-red-500 text-xs self-end">{i18n._(errors.stateTopic.message)}</p>
                                                )}
                                            </div>
                                        )}
                                    </div>

                                    {/* Group 2: Chunked Image Upload */}
                                    <div className="bg-white border border-gray-200 rounded-md p-3 flex flex-col gap-2.5">
                                        <span className="text-xs font-semibold text-gray-700">
                                            {i18n._('sys.application_management.adv_chunk_group')}
                                        </span>
                                        <Separator />
                                        <div className="flex justify-between items-center gap-3">
                                            <Label className="text-xs font-medium text-text-primary">
                                                {i18n._('sys.application_management.chunk_enable')}
                                            </Label>
                                            <Switch
                                              checked={mqttConfig.advanced?.chunk_enable ?? true}
                                              onCheckedChange={(checked) => setMqttConfig({
                                                  ...mqttConfig,
                                                  advanced: {
                                                      ...DEFAULT_ADVANCED,
                                                      ...(mqttConfig.advanced || {}),
                                                      chunk_enable: checked,
                                                  },
                                              })}
                                            />
                                        </div>
                                        {(mqttConfig.advanced?.chunk_enable ?? true) && (
                                            <>
                                                <div className="flex justify-between items-center gap-3">
                                                    <Label className="text-xs text-gray-600">
                                                        {i18n._('sys.application_management.chunk_threshold')}
                                                    </Label>
                                                    <Input
                                                      type="number"
                                                      min={1024}
                                                      max={2097152}
                                                      className="w-32 h-8 text-right shrink-0"
                                                      value={advDraft.chunk_threshold}
                                                      onChange={(e) => {
                                                          const raw = (e.target as HTMLInputElement).value.replace(/[^\d]/g, '');
                                                          setAdvDraft(prev => ({ ...prev, chunk_threshold: raw }));
                                                      }}
                                                      onBlur={() => {
                                                          const v = clampInt(advDraft.chunk_threshold, mqttConfig.advanced?.chunk_threshold ?? 1048576, 1024, 2097152);
                                                          setAdvDraft(prev => ({ ...prev, chunk_threshold: String(v) }));
                                                          setMqttConfig({
                                                              ...mqttConfig,
                                                              advanced: { ...DEFAULT_ADVANCED, ...(mqttConfig.advanced || {}), chunk_threshold: v },
                                                          });
                                                      }}
                                                    />
                                                </div>
                                                <div className="flex justify-between items-center gap-3">
                                                    <Label className="text-xs text-gray-600">
                                                        {i18n._('sys.application_management.chunk_size')}
                                                    </Label>
                                                    <Input
                                                      type="number"
                                                      min={1024}
                                                      max={524288}
                                                      className="w-32 h-8 text-right shrink-0"
                                                      value={advDraft.chunk_size}
                                                      onChange={(e) => {
                                                          const raw = (e.target as HTMLInputElement).value.replace(/[^\d]/g, '');
                                                          setAdvDraft(prev => ({ ...prev, chunk_size: raw }));
                                                      }}
                                                      onBlur={() => {
                                                          const v = clampInt(advDraft.chunk_size, mqttConfig.advanced?.chunk_size ?? 102400, 1024, 524288);
                                                          setAdvDraft(prev => ({ ...prev, chunk_size: String(v) }));
                                                          setMqttConfig({
                                                              ...mqttConfig,
                                                              advanced: { ...DEFAULT_ADVANCED, ...(mqttConfig.advanced || {}), chunk_size: v },
                                                          });
                                                      }}
                                                    />
                                                </div>
                                            </>
                                        )}
                                    </div>

                                    {/* Group 3: Connection Parameters */}
                                    <div className="bg-white border border-gray-200 rounded-md p-3 flex flex-col gap-2.5">
                                        <span className="text-xs font-semibold text-gray-700">
                                            {i18n._('sys.application_management.adv_conn_group')}
                                        </span>
                                        <Separator />
                                        <div className="flex justify-between items-center gap-3">
                                            <Label className="text-xs text-gray-600">
                                                {i18n._('sys.application_management.keepalive')}
                                            </Label>
                                            <Input
                                              type="number"
                                              min={1}
                                              max={65535}
                                              className="w-28 h-8 text-right shrink-0"
                                              value={advDraft.keepalive}
                                              onChange={(e) => {
                                                  const raw = (e.target as HTMLInputElement).value.replace(/[^\d]/g, '');
                                                  setAdvDraft(prev => ({ ...prev, keepalive: raw }));
                                              }}
                                              onBlur={() => {
                                                  const v = clampInt(advDraft.keepalive, mqttConfig.advanced?.keepalive ?? 180, 1, 65535);
                                                  setAdvDraft(prev => ({ ...prev, keepalive: String(v) }));
                                                  setMqttConfig({
                                                      ...mqttConfig,
                                                      advanced: { ...DEFAULT_ADVANCED, ...(mqttConfig.advanced || {}), keepalive: v },
                                                  });
                                              }}
                                            />
                                        </div>
                                        <div className="flex justify-between items-center gap-3">
                                            <Label className="text-xs text-gray-600">
                                                {i18n._('sys.application_management.timeout_ms')}
                                            </Label>
                                            <Input
                                              type="number"
                                              min={1}
                                              max={65535}
                                              className="w-28 h-8 text-right shrink-0"
                                              value={advDraft.timeout_ms}
                                              onChange={(e) => {
                                                  const raw = (e.target as HTMLInputElement).value.replace(/[^\d]/g, '');
                                                  setAdvDraft(prev => ({ ...prev, timeout_ms: raw }));
                                              }}
                                              onBlur={() => {
                                                  const v = clampInt(advDraft.timeout_ms, mqttConfig.advanced?.timeout_ms ?? 3000, 1, 65535);
                                                  setAdvDraft(prev => ({ ...prev, timeout_ms: String(v) }));
                                                  setMqttConfig({
                                                      ...mqttConfig,
                                                      advanced: { ...DEFAULT_ADVANCED, ...(mqttConfig.advanced || {}), timeout_ms: v },
                                                  });
                                              }}
                                            />
                                        </div>
                                    </div>
                                </div>
                            )}
                        </div>
                    </div>
                    {mqttConfig.connection.protocol_type === 'mqtts' && mqttsModule()}
                    <div className="w-full flex justify-end gap-2">
                        <Button variant="outline" className="w-20 mt-4" onClick={handleSaveMqttConfig}>
                            {i18n._('common.save')}
                        </Button>
                        <Button variant="primary" disabled={connectLoading} className="w-20 mt-4" onClick={() => (mqttConfig.status.connected ? disconnectMqtt() : connectMqtt())}>
                            {connectLoading ? (
                                <div className="w-full h-full flex items-center justify-center">
                                    <div className="w-4 h-4 rounded-full border-2 border-[#f24a00] border-t-transparent animate-spin" aria-label="loading" />

                                </div>
                            ) : (
                                mqttConfig.status.connected ? i18n._('common.disconnect') : i18n._('common.connect')
                            )}
                        </Button>
                    </div>
                </>
            )}
            {comfirmDialog()}
        </div>
    )
}