import { useEffect, useRef, useState } from 'preact/hooks';
import { useLingui } from '@lingui/react';
import { Label } from '@/components/ui/label';
import { Input } from '@/components/ui/input';
import { Button } from '@/components/ui/button';
import { Switch } from '@/components/ui/switch';
import { Separator } from '@/components/ui/separator';
import {
  Select,
  SelectContent,
  SelectItem,
  SelectTrigger,
  SelectValue,
} from '@/components/ui/select';
import { Tooltip, TooltipContent, TooltipTrigger } from '@/components/tooltip';
import SvgIcon from '@/components/svg-icon';
import Upload from '@/components/upload';
import { readCertificateFile } from '@/utils/readFile';
import systemApis, {
  type HttpOtaAuthType,
  type HttpOtaConfig,
  type HttpOtaStatus,
} from '@/services/api/system';
import { toast } from 'sonner';

const CERT_ACCEPT = {
  'application/x-x509-ca-cert': ['.crt'],
  'application/x-pem-file': ['.pem'],
  'application/x-x509-user-cert': ['.cer'],
};

const DEFAULT_CONFIG: HttpOtaConfig = {
  enable: false,
  url: '',
  auth_type: 'none',
  secret: '',
  channel: 'stable',
  time_node_count: 1,
  time_nodes: [10800],
  weekdays: [0],
  jitter_sec: 900,
  piggyback_window_sec: 600,
  min_battery_pct: 50,
  power_only: false,
};

function secToHHMM(sec: number): string {
  const s = ((Math.floor(sec) % 86400) + 86400) % 86400;
  const hh = Math.floor(s / 3600);
  const mm = Math.floor((s % 3600) / 60);
  return `${String(hh).padStart(2, '0')}:${String(mm).padStart(2, '0')}`;
}

function hhmmToSec(hhmm: string): number {
  const parts = hhmm.split(':');
  const h = Math.max(0, Math.min(23, Number(parts[0]) || 0));
  const m = Math.max(0, Math.min(59, Number(parts[1]) || 0));
  return h * 3600 + m * 60;
}

function formatUnixTime(ts: number): string {
  if (!ts || ts <= 0) return '-';
  const d = new Date(ts * 1000);
  const pad = (n: number) => String(n).padStart(2, '0');
  return `${d.getFullYear()}-${pad(d.getMonth() + 1)}-${pad(d.getDate())} ${pad(d.getHours())}:${pad(d.getMinutes())}:${pad(d.getSeconds())}`;
}

export default function HttpOtaSection() {
  const { i18n } = useLingui();
  const [expanded, setExpanded] = useState(false);
  const [advOpen, setAdvOpen] = useState(false);
  const [saving, setSaving] = useState(false);
  const [checking, setChecking] = useState(false);
  const [isSecretVisible, setIsSecretVisible] = useState(false);

  const [config, setConfig] = useState<HttpOtaConfig>(DEFAULT_CONFIG);
  const [savedConfig, setSavedConfig] = useState<HttpOtaConfig>(DEFAULT_CONFIG);
  const [status, setStatus] = useState<HttpOtaStatus | null>(null);
  const [caCertData, setCaCertData] = useState('');
  const [caCertFilename, setCaCertFilename] = useState('');
  const [initialHasCa, setInitialHasCa] = useState(false);
  const [caDirty, setCaDirty] = useState(false);
  const [urlError, setUrlError] = useState('');
  const [secretError, setSecretError] = useState('');
  const [scheduleError, setScheduleError] = useState('');
  const [jitterDraft, setJitterDraft] = useState(String(DEFAULT_CONFIG.jitter_sec));
  const [piggybackDraft, setPiggybackDraft] = useState(String(DEFAULT_CONFIG.piggyback_window_sec));
  const [minBatDraft, setMinBatDraft] = useState(String(DEFAULT_CONFIG.min_battery_pct));

  const mountedRef = useRef(true);
  const pollTimerRef = useRef<number | null>(null);
  const pollStartDelayRef = useRef<number | null>(null);
  const pollMetaRef = useRef<{
    prevLastCheckAt: number;
    sawNonIdle: boolean;
    startedAt: number;
  }>({ prevLastCheckAt: 0, sawNonIdle: false, startedAt: 0 });

  const stopPolling = () => {
    if (pollStartDelayRef.current !== null) {
      window.clearTimeout(pollStartDelayRef.current);
      pollStartDelayRef.current = null;
    }
    if (pollTimerRef.current !== null) {
      window.clearInterval(pollTimerRef.current);
      pollTimerRef.current = null;
    }
  };

  const fetchStatus = async (silent = true) => {
    try {
      const res = await systemApis.getHttpOtaStatusReq({ skipErrorToast: silent });
      if (!mountedRef.current) return;
      const data = res.data as HttpOtaStatus;
      setStatus(data);
      if (data) {
        if (data.state !== 'idle') {
          pollMetaRef.current.sawNonIdle = true;
        } else {
          const meta = pollMetaRef.current;
          const checkUpdated = data.last_check_at > 0 && data.last_check_at !== meta.prevLastCheckAt;
          const graceExpired = meta.startedAt === 0 || (Date.now() - meta.startedAt) >= 15000;
          if (meta.sawNonIdle || checkUpdated || graceExpired) {
            setChecking(false);
            stopPolling();
          }
        }
      }
    } catch {
      // Ignore transient errors during reboot or poll
    }
  };

  const startPolling = (initialDelayMs = 0) => {
    stopPolling();
    const beginInterval = () => {
      if (!mountedRef.current) return;
      pollStartDelayRef.current = null;
      fetchStatus(true);
      pollTimerRef.current = window.setInterval(() => {
        fetchStatus(true);
      }, 1500);
    };
    if (initialDelayMs > 0) {
      pollStartDelayRef.current = window.setTimeout(beginInterval, initialDelayMs);
    } else {
      beginInterval();
    }
  };

  const loadConfigAndStatus = async () => {
    try {
      const [cfgRes, stRes] = await Promise.all([
        systemApis.getHttpOtaConfigReq(),
        systemApis.getHttpOtaStatusReq({ skipErrorToast: true }),
      ]);
      if (!mountedRef.current) return;
      const cfg = cfgRes.data as HttpOtaConfig;
      const nodes = Array.isArray(cfg.time_nodes) ? cfg.time_nodes : [];
      const wdays = Array.isArray(cfg.weekdays) ? cfg.weekdays : [];
      const normalized: HttpOtaConfig = {
        ...DEFAULT_CONFIG,
        ...cfg,
        time_nodes: nodes,
        weekdays: nodes.map((_, idx) => wdays[idx] ?? 0),
        time_node_count: nodes.length,
      };
      setConfig(normalized);
      setSavedConfig(normalized);
      setJitterDraft(String(normalized.jitter_sec));
      setPiggybackDraft(String(normalized.piggyback_window_sec));
      setMinBatDraft(String(normalized.min_battery_pct));
      setCaDirty(false);

      if (cfg.has_custom_ca) {
        try {
          const certRes = await systemApis.getHttpOtaCaCertReq({ skipErrorToast: true });
          if (!mountedRef.current) return;
          setCaCertData(certRes.data?.ca_cert_data || '');
          setCaCertFilename('http-ota-ca.pem');
          setInitialHasCa(true);
        } catch {
          if (!mountedRef.current) return;
          setCaCertData('');
          setCaCertFilename('');
          setInitialHasCa(false);
        }
      } else {
        setCaCertData('');
        setCaCertFilename('');
        setInitialHasCa(false);
      }

      const st = stRes.data as HttpOtaStatus;
      setStatus(st);
      if (st && st.state !== 'idle') {
        pollMetaRef.current = {
          prevLastCheckAt: st.last_check_at || 0,
          sawNonIdle: true,
          startedAt: Date.now(),
        };
        setChecking(true);
        startPolling(1500);
      }
    } catch (err) {
      console.error('loadHttpOta failed', err);
    }
  };

  useEffect(() => {
    mountedRef.current = true;
    loadConfigAndStatus();
    return () => {
      mountedRef.current = false;
      stopPolling();
    };
  }, []);

  const parseClampedInt = (draft: string, fallback: number, min: number, max: number): number => {
    const trimmed = draft.trim();
    if (!trimmed) return fallback;
    const n = Number(trimmed);
    if (!Number.isFinite(n)) return fallback;
    return Math.max(min, Math.min(max, Math.round(n)));
  };

  const isDirty = caDirty
    || config.enable !== savedConfig.enable
    || config.url.trim() !== savedConfig.url.trim()
    || config.auth_type !== savedConfig.auth_type
    || config.secret !== savedConfig.secret
    || (config.channel.trim() || 'stable') !== (savedConfig.channel.trim() || 'stable')
    || config.power_only !== savedConfig.power_only
    || parseClampedInt(jitterDraft, 0, 0, 86400) !== savedConfig.jitter_sec
    || parseClampedInt(piggybackDraft, 0, 0, 86400) !== savedConfig.piggyback_window_sec
    || parseClampedInt(minBatDraft, 50, 0, 100) !== savedConfig.min_battery_pct
    || JSON.stringify(config.time_nodes) !== JSON.stringify(savedConfig.time_nodes)
    || JSON.stringify(config.weekdays) !== JSON.stringify(savedConfig.weekdays);

  const validate = (): boolean => {
    let ok = true;
    const trimmedUrl = (config.url || '').trim();
    if (
      (config.enable && !trimmedUrl)
      || (trimmedUrl && (!/^https?:\/\/.+/i.test(trimmedUrl) || trimmedUrl.length > 255))
    ) {
      setUrlError(i18n._('sys.system_management.http_ota_url_error'));
      ok = false;
    } else {
      setUrlError('');
    }
    if (config.auth_type !== 'none' && (!config.secret || config.secret.length > 127)) {
      setSecretError(i18n._('sys.system_management.http_ota_secret_error'));
      ok = false;
    } else {
      setSecretError('');
    }
    if (config.enable && config.time_nodes.length === 0) {
      setScheduleError(i18n._('sys.system_management.http_ota_schedule_empty_error'));
      ok = false;
    } else {
      setScheduleError('');
    }
    return ok;
  };

  const handleSave = async () => {
    if (!validate()) return;
    const jitterVal = parseClampedInt(jitterDraft, 0, 0, 86400);
    const piggybackVal = parseClampedInt(piggybackDraft, 0, 0, 86400);
    const minBatVal = parseClampedInt(minBatDraft, 50, 0, 100);
    let cfgSaved = false;
    try {
      setSaving(true);
      await systemApis.setHttpOtaConfigReq({
        enable: config.enable,
        url: config.url.trim(),
        auth_type: config.auth_type,
        secret: config.secret,
        channel: config.channel.trim() || 'stable',
        time_node_count: config.time_nodes.length,
        time_nodes: config.time_nodes,
        weekdays: config.weekdays,
        jitter_sec: jitterVal,
        piggyback_window_sec: piggybackVal,
        min_battery_pct: minBatVal,
        power_only: config.power_only,
      }, { skipErrorToast: true });
      cfgSaved = true;

      if (caDirty) {
        if (caCertData) {
          await systemApis.setHttpOtaCaCertReq({ ca_cert_data: caCertData }, { skipErrorToast: true });
        } else if (initialHasCa) {
          await systemApis.deleteHttpOtaCaCertReq({ skipErrorToast: true });
        }
      }

      await loadConfigAndStatus();
      toast.success(i18n._('sys.system_management.http_ota_save_ok'));
    } catch (err) {
      console.error('saveHttpOta failed', err);
      if (cfgSaved) {
        await loadConfigAndStatus();
      }
      toast.error(i18n._('sys.system_management.http_ota_save_failed'));
    } finally {
      setSaving(false);
    }
  };

  const handleCheckNow = async () => {
    if (!savedConfig.url.trim()) {
      toast.error(i18n._('sys.system_management.http_ota_need_url'));
      return;
    }
    if (isDirty) {
      toast.error(i18n._('sys.system_management.http_ota_unsaved_warn'));
      return;
    }
    try {
      setChecking(true);
      pollMetaRef.current = {
        prevLastCheckAt: status?.last_check_at || 0,
        sawNonIdle: false,
        startedAt: Date.now(),
      };
      await systemApis.triggerHttpOtaCheckReq({ skipErrorToast: true });
      toast.success(i18n._('sys.system_management.http_ota_check_started'));
      startPolling(600);
    } catch (err) {
      console.error('triggerHttpOtaCheck failed', err);
      setChecking(false);
      stopPolling();
      toast.error(i18n._('sys.system_management.http_ota_check_failed'));
    }
  };

  const handleClearBlacklist = async () => {
    try {
      await systemApis.clearHttpOtaBlacklistReq({ skipErrorToast: true });
      toast.success(i18n._('sys.system_management.http_ota_clear_blacklist_ok'));
      await fetchStatus(true);
    } catch (err) {
      console.error('clearHttpOtaBlacklist failed', err);
      toast.error(i18n._('sys.system_management.http_ota_clear_blacklist_failed'));
    }
  };

  const handleUploadCa = async (file: File) => {
    try {
      const data = await readCertificateFile(file);
      const trimmed = (data || '').trim();
      const byteLen = new TextEncoder().encode(trimmed).length;
      if (
        !trimmed
        || !trimmed.startsWith('-----BEGIN')
        || !trimmed.includes('-----END')
        || byteLen > 8192
      ) {
        toast.error(i18n._('sys.system_management.http_ota_ca_cert_invalid'));
        return;
      }
      setCaCertData(trimmed);
      setCaCertFilename(file.name);
      setCaDirty(true);
    } catch (err) {
      console.error('readCertificateFile failed', err);
      toast.error(i18n._('sys.system_management.http_ota_ca_cert_invalid'));
    }
  };

  const addNode = () => {
    if (config.time_nodes.length >= 4) return;
    if (scheduleError) setScheduleError('');
    setConfig({
      ...config,
      time_node_count: config.time_nodes.length + 1,
      time_nodes: [...config.time_nodes, 10800],
      weekdays: [...config.weekdays, 0],
    });
  };

  const removeNode = (idx: number) => {
    const nextNodes = config.time_nodes.filter((_, i) => i !== idx);
    const nextWdays = config.weekdays.filter((_, i) => i !== idx);
    setConfig({
      ...config,
      time_node_count: nextNodes.length,
      time_nodes: nextNodes,
      weekdays: nextWdays,
    });
  };

  const updateNodeTime = (idx: number, hhmm: string) => {
    const next = [...config.time_nodes];
    next[idx] = hhmmToSec(hhmm);
    setConfig({ ...config, time_nodes: next });
  };

  const updateNodeWeekday = (idx: number, wd: number) => {
    const next = [...config.weekdays];
    next[idx] = wd;
    setConfig({ ...config, weekdays: next });
  };

  const stateLabel = (st?: string) => {
    switch (st) {
      case 'checking': return i18n._('sys.system_management.http_ota_state_checking');
      case 'downloading': return i18n._('sys.system_management.http_ota_state_downloading');
      case 'verifying': return i18n._('sys.system_management.http_ota_state_verifying');
      case 'rebooting': return i18n._('sys.system_management.http_ota_state_rebooting');
      default: return i18n._('sys.system_management.http_ota_state_idle');
    }
  };

  const actionLabel = (act?: string) => {
    switch (act) {
      case 'none': return i18n._('sys.system_management.http_ota_action_none');
      case 'upgrade': return i18n._('sys.system_management.http_ota_action_upgrade');
      case 'defer': return i18n._('sys.system_management.http_ota_action_defer');
      case 'error': return i18n._('sys.system_management.http_ota_action_error');
      default: return act || '-';
    }
  };

  const phaseLabel = (ph?: string) => {
    switch (ph) {
      case 'done': return i18n._('sys.system_management.http_ota_phase_done');
      case 'rebooting': return i18n._('sys.system_management.http_ota_phase_rebooting');
      case 'boot_confirmed': return i18n._('sys.system_management.http_ota_phase_boot_confirmed');
      case 'rolled_back': return i18n._('sys.system_management.http_ota_phase_rolled_back');
      case 'failed': return i18n._('sys.system_management.http_ota_phase_failed');
      case 'skipped': return i18n._('sys.system_management.http_ota_phase_skipped');
      default: return ph || '-';
    }
  };

  const presetChannels = ['stable', 'beta', 'canary'];
  const customChannel = config.channel && !presetChannels.includes(config.channel) ? config.channel : '';

  const uploadSlot = (
    <>
      <SvgIcon icon="upload" />
      {i18n._('common.upload')}
    </>
  );

  const isBusy = status !== null && status.state !== 'idle';

  return (
    <div className="flex flex-col gap-2 mt-5 bg-gray-100 p-4 rounded-lg">
      {/* Collapsible header (collapsed by default) */}
      <button
        type="button"
        className="flex w-full items-center justify-between text-left"
        onClick={() => setExpanded(o => !o)}
      >
        <div className="flex items-center gap-2 min-w-0">
          <Label className="text-sm font-bold text-text-primary cursor-pointer">
            {i18n._('sys.system_management.http_ota_title')}
          </Label>
          <span
            className={`text-xs px-2 py-0.5 rounded-full shrink-0 ${
              config.enable
                ? 'bg-green-100 text-green-700'
                : 'bg-gray-200 text-gray-500'
            }`}
          >
            {config.enable
              ? i18n._('sys.system_management.http_ota_enabled')
              : i18n._('sys.system_management.http_ota_disabled')}
          </span>
        </div>
        <span className="inline-flex h-4 w-4 shrink-0 items-center justify-center text-gray-500">
          <SvgIcon
            icon="right"
            className={`h-4 w-4 transition-transform duration-200 ${
              expanded ? 'rotate-90' : 'rotate-0'
            }`}
          />
        </span>
      </button>

      {expanded && (
        <div className="flex flex-col gap-2 mt-2">
          <p className="text-xs text-gray-500">
            {i18n._('sys.system_management.http_ota_desc')}
          </p>
          <Separator />

          {/* Enable switch */}
          <div className="flex justify-between items-center py-1">
            <Label>{i18n._('sys.system_management.http_ota_enable')}</Label>
            <Switch
              checked={config.enable}
              onCheckedChange={(v) => {
                setConfig({ ...config, enable: v });
                if (!v) {
                  setUrlError('');
                  setScheduleError('');
                }
              }}
            />
          </div>
          <Separator />

          {/* Server URL */}
          <div className="flex flex-col gap-1">
            <div className="flex flex-col sm:flex-row gap-2 sm:justify-between sm:items-center">
              <Label className="shrink-0">
                {i18n._('sys.system_management.http_ota_url')}
              </Label>
              <Input
                placeholder={i18n._('sys.system_management.http_ota_url_placeholder')}
                variant="ghost"
                value={config.url}
                onChange={(e) => {
                  setConfig({ ...config, url: (e.target as HTMLInputElement).value });
                  if (urlError) setUrlError('');
                }}
              />
            </div>
            {urlError && (
              <p className="text-red-500 text-xs self-end">{urlError}</p>
            )}
          </div>
          <Separator />

          {/* Auth type */}
          <div className="flex justify-between items-center gap-2">
            <Label>{i18n._('sys.system_management.http_ota_auth_type')}</Label>
            <Select
              value={config.auth_type}
              onValueChange={(v) => {
                setConfig({ ...config, auth_type: v as HttpOtaAuthType });
                if (v === 'none' || secretError) setSecretError('');
              }}
            >
              <SelectTrigger className="bg-transparent border-0 !shadow-none !outline-none focus:!ring-0 w-fit text-right">
                <SelectValue />
              </SelectTrigger>
              <SelectContent>
                <SelectItem value="none">
                  {i18n._('sys.system_management.http_ota_auth_none')}
                </SelectItem>
                <SelectItem value="bearer">Bearer</SelectItem>
                <SelectItem value="basic">Basic</SelectItem>
                <SelectItem value="custom">
                  {i18n._('sys.system_management.http_ota_auth_custom')}
                </SelectItem>
              </SelectContent>
            </Select>
          </div>

          {config.auth_type !== 'none' && (
            <>
              <Separator />
              <div className="flex flex-col gap-1">
                <div className="flex gap-2 justify-between items-center">
                  <Label className="shrink-0">
                    {i18n._('sys.system_management.http_ota_secret')}
                  </Label>
                  <div className="flex flex-1 gap-2 justify-between items-center">
                    <Input
                      placeholder={i18n._('common.please_enter')}
                      type={isSecretVisible ? 'text' : 'password'}
                      variant="ghost"
                      value={config.secret}
                      onChange={(e) => {
                        setConfig({
                          ...config,
                          secret: (e.target as HTMLInputElement).value,
                        });
                        if (secretError) setSecretError('');
                      }}
                    />
                    <button
                      type="button"
                      onClick={(e) => {
                        e.preventDefault();
                        setIsSecretVisible(v => !v);
                      }}
                      className="flex items-center bg-transparent pr-2 border-none cursor-pointer"
                    >
                      <SvgIcon
                        className="w-4 h-4"
                        icon={isSecretVisible ? 'visibility' : 'visibility_off'}
                      />
                    </button>
                  </div>
                </div>
                {secretError && (
                  <p className="text-red-500 text-xs self-end">{secretError}</p>
                )}
              </div>
            </>
          )}
          <Separator />

          {/* Custom CA Certificate */}
          <div className="flex flex-wrap justify-between items-center gap-2">
            <div className="flex items-center gap-1.5">
              <Label>{i18n._('sys.system_management.http_ota_ca_cert')}</Label>
              <Tooltip>
                <TooltipTrigger>
                  <SvgIcon icon="info" className="w-4 h-4" />
                </TooltipTrigger>
                <TooltipContent className="max-w-80 text-pretty">
                  {i18n._('sys.system_management.http_ota_ca_cert_tooltip')}
                </TooltipContent>
              </Tooltip>
            </div>
            <div className="flex items-center gap-2">
              {caCertFilename ? (
                <p className="text-xs text-text-primary">{caCertFilename}</p>
              ) : (
                <p className="text-xs text-gray-400">
                  {i18n._('sys.system_management.http_ota_ca_cert_placeholder')}
                </p>
              )}
              <Upload
                slot={uploadSlot}
                type="button"
                onFileChange={handleUploadCa}
                accept={CERT_ACCEPT}
                fileType={['.crt', '.pem', '.cer']}
                maxSize={1024 * 8}
                multiple={false}
              />
              {caCertFilename && (
                <Button
                  variant="outline"
                  size="sm"
                  onClick={() => {
                    setCaCertData('');
                    setCaCertFilename('');
                    setCaDirty(initialHasCa);
                  }}
                >
                  {i18n._('common.clear')}
                </Button>
              )}
            </div>
          </div>
          <Separator />

          {/* Fixed Time-of-Day Schedule Nodes */}
          <div className="flex flex-col gap-2">
            <div className="flex justify-between items-center">
              <div className="flex items-center gap-1.5">
                <Label>{i18n._('sys.system_management.http_ota_schedule')}</Label>
                <Tooltip>
                  <TooltipTrigger>
                    <SvgIcon icon="info" className="w-4 h-4" />
                  </TooltipTrigger>
                  <TooltipContent className="max-w-80 text-pretty">
                    {i18n._('sys.system_management.http_ota_schedule_hint')}
                  </TooltipContent>
                </Tooltip>
              </div>
              <Button
                variant="outline"
                size="sm"
                disabled={config.time_nodes.length >= 4}
                onClick={addNode}
              >
                + {i18n._('sys.system_management.http_ota_add_node')}
              </Button>
            </div>

            {config.time_nodes.map((sec, idx) => (
              <div
                key={idx}
                className="flex items-center justify-between gap-2 bg-white px-3 py-2 rounded-md border border-gray-200"
              >
                <div className="flex items-center gap-2 flex-wrap">
                  <input
                    type="time"
                    className="border border-gray-300 rounded px-2 py-1 text-sm bg-white"
                    value={secToHHMM(sec)}
                    onChange={e => updateNodeTime(idx, (e.target as HTMLInputElement).value)}
                  />
                  <Select
                    value={String(config.weekdays[idx] ?? 0)}
                    onValueChange={v => updateNodeWeekday(idx, Number(v))}
                  >
                    <SelectTrigger className="h-8 w-28 text-sm">
                      <SelectValue />
                    </SelectTrigger>
                    <SelectContent>
                      <SelectItem value="0">{i18n._('sys.system_management.http_ota_weekday_all')}</SelectItem>
                      <SelectItem value="1">{i18n._('sys.system_management.http_ota_weekday_1')}</SelectItem>
                      <SelectItem value="2">{i18n._('sys.system_management.http_ota_weekday_2')}</SelectItem>
                      <SelectItem value="3">{i18n._('sys.system_management.http_ota_weekday_3')}</SelectItem>
                      <SelectItem value="4">{i18n._('sys.system_management.http_ota_weekday_4')}</SelectItem>
                      <SelectItem value="5">{i18n._('sys.system_management.http_ota_weekday_5')}</SelectItem>
                      <SelectItem value="6">{i18n._('sys.system_management.http_ota_weekday_6')}</SelectItem>
                      <SelectItem value="7">{i18n._('sys.system_management.http_ota_weekday_7')}</SelectItem>
                    </SelectContent>
                  </Select>
                </div>
                <Button
                  variant="outline"
                  size="sm"
                  onClick={() => removeNode(idx)}
                >
                  {i18n._('common.delete')}
                </Button>
              </div>
            ))}
            {scheduleError && (
              <p className="text-red-500 text-xs self-end">{scheduleError}</p>
            )}
          </div>
          <Separator />

          {/* Advanced Policy (nested collapsible) */}
          <div className="flex flex-col gap-2">
            <button
              type="button"
              className="flex w-full items-center justify-between text-left py-1"
              onClick={() => setAdvOpen(o => !o)}
            >
              <Label className="text-xs text-gray-600 cursor-pointer">
                {i18n._('sys.system_management.http_ota_advanced')}
              </Label>
              <SvgIcon
                icon="right"
                className={`h-3.5 w-3.5 text-gray-500 transition-transform duration-200 ${
                  advOpen ? 'rotate-90' : 'rotate-0'
                }`}
              />
            </button>
            {advOpen && (
              <div className="flex flex-col divide-y divide-gray-100 border border-gray-200 rounded-md px-3 py-1 bg-white">
                {/* Release Channel */}
                <div className="flex justify-between items-center gap-3 py-2.5">
                  <div className="flex flex-col gap-0.5 min-w-0">
                    <Label className="text-xs font-medium text-text-primary">
                      {i18n._('sys.system_management.http_ota_channel')}
                    </Label>
                    <span className="text-[11px] text-gray-400 leading-snug">
                      {i18n._('sys.system_management.http_ota_channel_desc')}
                    </span>
                  </div>
                  <Select
                    value={config.channel || 'stable'}
                    onValueChange={v => setConfig({ ...config, channel: v })}
                  >
                    <SelectTrigger className="h-8 w-36 shrink-0 text-xs bg-white">
                      <SelectValue />
                    </SelectTrigger>
                    <SelectContent>
                      <SelectItem value="stable">
                        {i18n._('sys.system_management.http_ota_channel_stable')}
                      </SelectItem>
                      <SelectItem value="beta">
                        {i18n._('sys.system_management.http_ota_channel_beta')}
                      </SelectItem>
                      <SelectItem value="canary">
                        {i18n._('sys.system_management.http_ota_channel_canary')}
                      </SelectItem>
                      {customChannel && (
                        <SelectItem value={customChannel}>{customChannel}</SelectItem>
                      )}
                    </SelectContent>
                  </Select>
                </div>

                {/* Stagger Window */}
                <div className="flex justify-between items-center gap-3 py-2.5">
                  <div className="flex flex-col gap-0.5 min-w-0">
                    <Label className="text-xs font-medium text-text-primary">
                      {i18n._('sys.system_management.http_ota_jitter')}
                    </Label>
                    <span className="text-[11px] text-gray-400 leading-snug">
                      {i18n._('sys.system_management.http_ota_jitter_hint')}
                    </span>
                  </div>
                  <Input
                    type="number"
                    min={0}
                    max={86400}
                    className="w-24 shrink-0 text-right"
                    value={jitterDraft}
                    onChange={e => setJitterDraft((e.target as HTMLInputElement).value)}
                    onBlur={() => {
                      const v = parseClampedInt(jitterDraft, 0, 0, 86400);
                      setJitterDraft(String(v));
                      setConfig(prev => ({ ...prev, jitter_sec: v }));
                    }}
                  />
                </div>

                {/* Wake Merge Window */}
                <div className="flex justify-between items-center gap-3 py-2.5">
                  <div className="flex flex-col gap-0.5 min-w-0">
                    <Label className="text-xs font-medium text-text-primary">
                      {i18n._('sys.system_management.http_ota_piggyback')}
                    </Label>
                    <span className="text-[11px] text-gray-400 leading-snug">
                      {i18n._('sys.system_management.http_ota_piggyback_hint')}
                    </span>
                  </div>
                  <Input
                    type="number"
                    min={0}
                    max={86400}
                    className="w-24 shrink-0 text-right"
                    value={piggybackDraft}
                    onChange={e => setPiggybackDraft((e.target as HTMLInputElement).value)}
                    onBlur={() => {
                      const v = parseClampedInt(piggybackDraft, 0, 0, 86400);
                      setPiggybackDraft(String(v));
                      setConfig(prev => ({ ...prev, piggyback_window_sec: v }));
                    }}
                  />
                </div>

                {/* External Power Only */}
                <div className="flex justify-between items-center gap-3 py-2.5">
                  <Label className="text-xs font-medium text-text-primary">
                    {i18n._('sys.system_management.http_ota_power_only')}
                  </Label>
                  <Switch
                    checked={config.power_only}
                    onCheckedChange={v => setConfig({ ...config, power_only: v })}
                  />
                </div>

                {/* Min Battery (hidden when External Power Only is enabled) */}
                {!config.power_only && (
                  <div className="flex justify-between items-center gap-3 py-2.5">
                    <Label className="text-xs font-medium text-text-primary">
                      {i18n._('sys.system_management.http_ota_min_battery')}
                    </Label>
                    <Input
                      type="number"
                      min={0}
                      max={100}
                      className="w-24 shrink-0 text-right"
                      value={minBatDraft}
                      onChange={e => setMinBatDraft((e.target as HTMLInputElement).value)}
                      onBlur={() => {
                        const v = parseClampedInt(minBatDraft, 50, 0, 100);
                        setMinBatDraft(String(v));
                        setConfig(prev => ({ ...prev, min_battery_pct: v }));
                      }}
                    />
                  </div>
                )}
              </div>
            )}
          </div>
          <Separator />

          {/* Status & Progress Panel */}
          {status && (
            <div className="flex flex-col gap-1.5 text-xs bg-white border border-gray-200 rounded-md p-3">
              <div className="flex justify-between">
                <span className="text-gray-500">{i18n._('sys.system_management.http_ota_status')}</span>
                <span className="font-medium text-text-primary">
                  {stateLabel(status.state)}
                  {isBusy && status.active_type ? ` (${status.active_type} ${status.active_version} · ${status.percent}%)` : ''}
                </span>
              </div>

              {isBusy && (
                <div className="w-full h-2 bg-gray-200 rounded overflow-hidden my-1">
                  <div
                    className="h-full bg-primary transition-all duration-300"
                    style={{ width: `${Math.min(100, Math.max(0, status.percent))}%` }}
                  />
                </div>
              )}

              <div className="flex justify-between">
                <span className="text-gray-500">{i18n._('sys.system_management.http_ota_next_check')}</span>
                <span className="text-text-primary">
                  {status.next_check_at > 0 ? formatUnixTime(status.next_check_at) : i18n._('sys.system_management.http_ota_never')}
                </span>
              </div>

              {status.defer_due_at > 0 && (
                <div className="flex justify-between">
                  <span className="text-gray-500">{i18n._('sys.system_management.http_ota_defer_until')}</span>
                  <span className="text-orange-600 font-medium">
                    {formatUnixTime(status.defer_due_at)}
                  </span>
                </div>
              )}

              <div className="flex justify-between gap-2">
                <span className="text-gray-500 shrink-0">{i18n._('sys.system_management.http_ota_last_check')}</span>
                <span className="text-text-primary text-right truncate">
                  {status.last_check_at > 0
                    ? `${formatUnixTime(status.last_check_at)} · ${actionLabel(status.last_action)}${status.last_http_status ? ` (HTTP ${status.last_http_status})` : ''}${status.last_message ? ` · ${status.last_message}` : ''}`
                    : i18n._('sys.system_management.http_ota_never')}
                </span>
              </div>

              {status.last_ota && (
                <div className="flex justify-between items-center gap-2">
                  <span className="text-gray-500 shrink-0">{i18n._('sys.system_management.http_ota_last_result')}</span>
                  <div className="flex items-center gap-2 min-w-0">
                    <span className="text-text-primary text-right truncate">
                      {`${status.last_ota.type} ${status.last_ota.from_version} → ${status.last_ota.to_version} · ${phaseLabel(status.last_ota.phase)} (${status.last_ota.code})`}
                    </span>
                    {(status.last_ota.phase === 'failed' || status.last_ota.phase === 'rolled_back') && (
                      <button
                        type="button"
                        className="text-[11px] text-primary hover:underline shrink-0 cursor-pointer"
                        onClick={handleClearBlacklist}
                      >
                        {i18n._('sys.system_management.http_ota_clear_blacklist')}
                      </button>
                    )}
                  </div>
                </div>
              )}
            </div>
          )}

          {/* Action buttons */}
          <div className="flex justify-end gap-2 mt-2">
            <Button
              variant="outline"
              disabled={checking || isBusy || saving || !savedConfig.url.trim()}
              onClick={handleCheckNow}
            >
              {checking || isBusy
                ? i18n._('sys.system_management.http_ota_checking')
                : i18n._('sys.system_management.http_ota_check_now')}
            </Button>
            <Button
              variant="primary"
              disabled={saving || isBusy}
              onClick={handleSave}
            >
              {i18n._('common.save')}
            </Button>
          </div>
        </div>
      )}
    </div>
  );
}
