/** Main interface for the RealtimeKit app configured for your binding. */
interface RealtimeKitBinding {
  /**
   * Creates a meeting and returns its details along with a method for adding
   * participants.
   */
  createMeeting(
    options?: RealtimeKitCreateMeetingOptions
  ): Promise<RealtimeKitMeeting>;
  /**
   * Gets a meeting by its ID and returns its details along with methods for
   * this meeting.
   */
  getMeetingById(meetingId: string): Promise<RealtimeKitMeeting>;
  /** Lists the meetings of the app, one page at a time. */
  listMeetings(
    query?: RealtimeKitListMeetingsQuery
  ): Promise<RealtimeKitPage<RealtimeKitMeetingDetails>>;
  /**
   * Creates a preset and returns its details along with methods for this
   * preset.
   */
  createPreset(options: RealtimeKitPresetOptions): Promise<RealtimeKitPreset>;
  /**
   * Gets a preset by its ID and returns its details along with methods for
   * this preset.
   */
  getPresetById(presetId: string): Promise<RealtimeKitPreset>;
  /**
   * Lists the presets of the app, one page at a time. Each preset in the list
   * has only its ID, name, and timestamps.
   */
  listPresets(
    query?: RealtimeKitListPresetsQuery
  ): Promise<RealtimeKitPage<RealtimeKitPresetSummary>>;
  /**
   * Gets a recording by its ID and returns its details along with methods for
   * this recording.
   */
  getRecordingById(recordingId: string): Promise<RealtimeKitRecording>;
  /** Lists the recordings of the app, one page at a time. */
  listRecordings(
    query?: RealtimeKitListRecordingsQuery
  ): Promise<RealtimeKitPage<RealtimeKitRecordingDetails>>;
  /**
   * Creates a webhook and returns its details along with methods for this
   * webhook.
   */
  createWebhook(
    options: RealtimeKitWebhookOptions
  ): Promise<RealtimeKitWebhook>;
  /**
   * Gets a webhook by its ID and returns its details along with methods for
   * this webhook.
   */
  getWebhookById(webhookId: string): Promise<RealtimeKitWebhook>;
  /**
   * Lists all webhooks of the app. If the app has no webhooks, the call fails
   * with a ResourceNotFound error.
   */
  listWebhooks(): Promise<RealtimeKitWebhookDetails[]>;
  /** Lists the event names that a webhook can be triggered by. */
  listWebhookEventTypes(): Promise<RealtimeKitWebhookEvent[]>;
  /** Gets session and recording statistics of the app for each day. */
  getSessionRecordingAnalyticsByDay(
    query?: RealtimeKitSessionRecordingAnalyticsQuery
  ): Promise<RealtimeKitSessionRecordingAnalytics>;
  /** Gets the livestream statistics of the app. */
  getLivestreamAnalytics(
    query?: RealtimeKitLivestreamAnalyticsQuery
  ): Promise<RealtimeKitLivestreamAnalytics>;
  /** Gets the livestream statistics of the app for each day. */
  getLivestreamAnalyticsByDay(
    query?: RealtimeKitLivestreamAnalyticsQuery
  ): Promise<RealtimeKitLivestreamDayAnalytics[]>;
  /**
   * Gets a session by its ID and returns its details along with methods for
   * this session.
   */
  getSessionById(
    sessionId: string,
    query?: RealtimeKitGetSessionQuery
  ): Promise<RealtimeKitSession>;
  /** Lists the sessions of the app, one page at a time. */
  listSessions(
    query?: RealtimeKitListSessionsQuery
  ): Promise<RealtimeKitSessionsPage>;
  /**
   * Gets a session participant by the ID of their peer, with the call
   * statistics report of that peer.
   */
  getPeerReport(
    peerId: string,
    query?: RealtimeKitPeerReportQuery
  ): Promise<RealtimeKitPeerReportResult>;
}

/** Paging and filters for listing meetings. */
interface RealtimeKitListMeetingsQuery {
  /**
   * Page number, starting at 1.
   * @default 1
   */
  page_no?: number;
  /**
   * Meetings per page, between 1 and 200.
   * @default 25
   */
  per_page?: number;
  /** Only meetings created at or after this ISO date-time string. */
  start_time?: string;
  /** Only meetings created at or before this ISO date-time string. */
  end_time?: string;
  /** Only meetings whose ID or title contains this text. Case is ignored. */
  search?: string;
  /** Only meetings with this status. */
  status?: 'ACTIVE' | 'INACTIVE';
  /**
   * Only meetings under this parent meeting. If left out, only meetings
   * without a parent meeting are listed.
   */
  parent_meeting_id?: string;
}

/** Paging for listing the participants of a meeting. */
interface RealtimeKitListParticipantsQuery {
  /**
   * Page number, starting at 1.
   * @default 1
   */
  page_no?: number;
  /**
   * Participants per page, between 1 and 200.
   * @default 25
   */
  per_page?: number;
}

/** One page of a list. */
interface RealtimeKitPage<Item> {
  /** Items on this page. */
  data: Item[];
  /** Where this page is in the full list. */
  paging: RealtimeKitPaging;
}

/** Position of a page in the full list. */
interface RealtimeKitPaging {
  /** Number of items in the full list. */
  total_count: number;
  /** Position of the first item on this page, starting at 1. */
  start_offset: number;
  /** Position of the last item on this page. */
  end_offset: number;
}

/** Meeting fields to change. Fields that are left out keep their value. */
interface RealtimeKitUpdateMeetingOptions {
  /** Human-readable meeting title. */
  title?: string;
  /** Participants cannot join an INACTIVE meeting. */
  status?: 'ACTIVE' | 'INACTIVE';
  /** Name of the preferred region for the meeting. */
  preferred_region_name?: string;
  /** Start recording when a participant joins. */
  record_on_start?: boolean;
  /** Start livestreaming when the meeting starts. */
  live_stream_on_start?: boolean;
  /** Retain meeting chat for a week. */
  persist_chat?: boolean;
  /** Meeting recording settings, which take precedence over app settings. */
  recording_config?: RealtimeKitRecordingConfig;
  /** Transcription and summarization settings. */
  ai_config?: RealtimeKitAIConfig;
  /** Generate a meeting summary; requires transcription. */
  summarize_on_end?: boolean;
  /** Generate a transcript when the meeting ends. */
  transcribe_on_end?: boolean;
  /**
   * Seconds a session stays active after its last participant leaves.
   * Between 60 and 600.
   */
  session_keep_alive_time_in_secs?: number;
  /** Enable SIP for the meeting. */
  enable_sip?: boolean;
}

/**
 * Meeting settings that replace the current settings. Boolean settings that
 * are left out are set to false. Other settings that are left out keep their
 * value. To change the status, use update().
 */
type RealtimeKitReplaceMeetingOptions = Omit<
  RealtimeKitUpdateMeetingOptions,
  'status' | 'enable_sip'
>;

/** Participant fields to change. Fields that are left out keep their value. */
interface RealtimeKitUpdateParticipantOptions {
  /** Participant display name. */
  name?: string;
  /** URL of the participant's profile picture. */
  picture?: string;
  /** Name of an existing preset to apply, such as group_call_host. */
  preset_name?: string;
}

/** Participant details that replace the current details. */
interface RealtimeKitReplaceParticipantOptions {
  /** Your unique identifier for the participant, such as a user ID or email. */
  custom_participant_id: string;
  /** Name of an existing preset to apply, such as group_call_host. */
  preset_name: string;
  /** Participant display name. */
  name?: string;
  /** URL of the participant's profile picture. */
  picture?: string;
}

/** A new join token for a participant. */
interface RealtimeKitParticipantToken {
  /** Sensitive authentication token used to join the meeting. Do not log it. */
  token: string;
  /** Time from which the token is valid, as a UTC date-time string. */
  not_before: string;
  /** Time at which the token expires, as a UTC date-time string. */
  expires_on: string;
}

/** Settings for creating a meeting. */
interface RealtimeKitCreateMeetingOptions {
  /** Human-readable meeting title. */
  title?: string | null;
  /**
   * Start recording when a participant joins.
   * @default false
   */
  record_on_start?: boolean | null;
  /**
   * Start livestreaming when the meeting starts.
   * @default false
   */
  live_stream_on_start?: boolean | null;
  /** Meeting recording settings, which take precedence over app settings. */
  recording_config?: RealtimeKitRecordingConfig;
  /** Transcription and summarization settings. */
  ai_config?: RealtimeKitAIConfig;
  /**
   * Retain meeting chat for a week.
   * @default false
   */
  persist_chat?: boolean;
  /**
   * Generate a meeting summary; requires transcription.
   * @default false
   */
  summarize_on_end?: boolean;
  /**
   * Generate a transcript when the meeting ends.
   * @default false
   */
  transcribe_on_end?: boolean;
  /**
   * Seconds a session stays active after its last participant leaves.
   * Between 60 and 600.
   * @default 60
   */
  session_keep_alive_time_in_secs?: number;
}

/** Details of the participant to add to a meeting. */
interface RealtimeKitAddParticipantOptions {
  /** Your unique identifier for the participant, such as a user ID or email. */
  custom_participant_id: string;
  /** Name of an existing preset to apply, such as group_call_host. */
  preset_name: string;
  /** Participant display name. */
  name?: string | null;
  /** URL of the participant's profile picture. */
  picture?: string | null;
  /** Validity window for the participant authentication token. */
  token?: RealtimeKitParticipantTokenValidity;
}

/**
 * Controls when a participant's join token can be used.
 * The token is valid from not_before up to, but not including, expires_on.
 * The validity period cannot exceed 100 days and defaults to 100 days from now.
 */
interface RealtimeKitParticipantTokenValidity {
  /** RFC 3339 timestamp with a timezone; defaults to now and may be in the past. */
  not_before?: string;
  /**
   * RFC 3339 timestamp with a timezone; must be in the future when issued.
   * Defaults to not_before plus 100 days.
   */
  expires_on?: string;
}

/** Participant details, without a join token. */
interface RealtimeKitParticipantDetails {
  /** Participant UUID. */
  id: string;
  /** The unique participant identifier you provided when adding the participant. */
  custom_participant_id: string;
  /** Preset applied to the participant. */
  preset_name: string;
  /** Supplied participant display name. */
  name?: string | null;
  /** URL of the participant's profile picture. */
  picture?: string | null;
  /** When the participant was created, as an ISO date-time string. */
  created_at: string;
  /** When the participant was last updated, as an ISO date-time string. */
  updated_at: string;
}

/** Participant details and the authentication token needed to join the meeting. */
interface RealtimeKitParticipant extends RealtimeKitParticipantDetails {
  /** Sensitive authentication token used to join the meeting. Do not log it. */
  token: string;
  /** Time from which the token is valid, as a UTC date-time string. */
  not_before?: string;
  /** Time at which the token expires, as a UTC date-time string. */
  expires_on?: string;
}

/** Meeting details, without methods. */
interface RealtimeKitMeetingDetails {
  /** Unique identifier of the meeting. */
  readonly id: string;
  /** Human-readable meeting title. */
  title?: string;
  /** When the meeting was created, as an ISO date-time string. */
  readonly created_at: string;
  /** When the meeting was last updated, as an ISO date-time string. */
  readonly updated_at: string;
  /** Whether recording starts when a participant joins. */
  record_on_start?: boolean;
  /** Whether livestreaming starts when the meeting starts. */
  live_stream_on_start?: boolean;
  /** Whether meeting chat persists for a week. */
  persist_chat?: boolean;
  /** Whether a meeting summary is generated using transcripts. */
  summarize_on_end?: boolean;
  /** Whether a transcript is generated when the meeting ends. */
  transcribe_on_end?: boolean;
  /** Recording settings for the meeting. Storage credentials are not included. */
  recording_config?: RealtimeKitRecordingConfigResponse;
  /** Transcription and summarization settings. */
  ai_config?: RealtimeKitAIConfig;
  /** Participants cannot join an INACTIVE meeting. */
  status?: 'ACTIVE' | 'INACTIVE';
  /**
   * Session keep-alive duration, 60 to 600 seconds.
   * @default 60
   */
  session_keep_alive_time_in_secs?: number;
}

/**
 * Meeting details from when the meeting was created or loaded, along with
 * methods for this meeting. The details do not change when you call
 * update() or replace(). Those methods return the new details.
 * Use `using` to release the meeting handle when finished.
 */
interface RealtimeKitMeeting extends RealtimeKitMeetingDetails, Disposable {
  /**
   * Adds a participant to this meeting and returns their details and join token.
   */
  addParticipant(
    options: RealtimeKitAddParticipantOptions
  ): Promise<RealtimeKitParticipant>;
  /** Changes some fields of this meeting and returns the new details. */
  update(
    options: RealtimeKitUpdateMeetingOptions
  ): Promise<RealtimeKitMeetingDetails>;
  /** Replaces the settings of this meeting and returns the new details. */
  replace(
    options: RealtimeKitReplaceMeetingOptions
  ): Promise<RealtimeKitMeetingDetails>;
  /** Gets a participant of this meeting. The result has no join token. */
  getParticipantById(
    participantId: string
  ): Promise<RealtimeKitParticipantDetails>;
  /** Lists the participants of this meeting, one page at a time. */
  listParticipants(
    query?: RealtimeKitListParticipantsQuery
  ): Promise<RealtimeKitPage<RealtimeKitParticipantDetails>>;
  /**
   * Changes some fields of a participant and returns the new details with a
   * new join token.
   */
  updateParticipant(
    participantId: string,
    options: RealtimeKitUpdateParticipantOptions
  ): Promise<RealtimeKitParticipant>;
  /**
   * Replaces the details of a participant and returns the new details with a
   * new join token. The participant gets a new ID. Use the ID in the result
   * for later calls.
   */
  replaceParticipant(
    participantId: string,
    options: RealtimeKitReplaceParticipantOptions
  ): Promise<RealtimeKitParticipant>;
  /** Removes a participant from this meeting and returns the removed participant. */
  deleteParticipant(
    participantId: string
  ): Promise<RealtimeKitParticipantDetails>;
  /**
   * Issues a new join token for a participant. Tokens that were issued
   * before stay valid.
   */
  refreshParticipantToken(
    participantId: string,
    options?: RealtimeKitParticipantTokenValidity
  ): Promise<RealtimeKitParticipantToken>;
  /**
   * Starts recording this meeting and returns the recording details along
   * with methods for this recording.
   */
  startRecording(
    options?: RealtimeKitStartRecordingOptions
  ): Promise<RealtimeKitRecording>;
  /** Starts recording the audio track of each participant of this meeting. */
  startTrackRecording(
    options?: RealtimeKitStartTrackRecordingOptions
  ): Promise<RealtimeKitTrackRecordingResult>;
  /**
   * Gets the recording of this meeting that is in progress or paused. If there
   * is none, the call fails with a ResourceNotFound error.
   */
  getActiveRecording(): Promise<RealtimeKitRecording>;
  /**
   * Gets the live session of this meeting, along with methods for this
   * session. If the meeting has no live session, the call fails with a
   * ResourceNotFound error.
   */
  getActiveSession(): Promise<RealtimeKitActiveSession>;
}

/** Meeting-level recording settings, overriding the app's recording settings. */
interface RealtimeKitRecordingConfig {
  /** Maximum recording duration in seconds, between 60 and 86400. */
  max_seconds?: number;
  /** Prefix added to the recording file name. */
  file_name_prefix?: string;
  /** Recorded video encoding, dimensions, and watermark settings. */
  video_config?: RealtimeKitVideoConfig;
  /** Recorded audio encoding and channel settings. */
  audio_config?: RealtimeKitAudioConfig;
  /** Storage destination and credentials for uploading recordings. */
  storage_config?: RealtimeKitStorageConfig;
  /** Whether recordings are uploaded to RealtimeKit's bucket. */
  realtimekit_bucket_config?: RealtimeKitBucketConfig;
  /** Destination for live-streaming the recording. */
  live_streaming_config?: RealtimeKitLivestreamingConfig;
}

/** Recording settings for a meeting, with storage credentials omitted. */
interface RealtimeKitRecordingConfigResponse extends Omit<
  RealtimeKitRecordingConfig,
  'storage_config'
> {
  /** Destination storage with access keys, secrets, passwords, and keys omitted. */
  storage_config?: RealtimeKitStorageConfigResponse;
}

/** Video settings for meeting recordings. */
interface RealtimeKitVideoConfig {
  /**
   * Video codec.
   * @default 'H264'
   */
  codec?: 'H264' | 'VP8' | 'VP9';
  /**
   * Video width in pixels, between 1 and 1920.
   * @default 1280
   */
  width?: number;
  /**
   * Video height in pixels, between 1 and 1920.
   * @default 720
   */
  height?: number;
  /** Watermark image, dimensions, and placement. */
  watermark?: {
    /** URL of the watermark image. */
    url?: string;
    /** Watermark dimensions in pixels. */
    size?: {
      /** Watermark width; minimum 1 pixel. */
      width?: number;
      /** Watermark height; minimum 1 pixel. */
      height?: number;
    };
    /**
     * Watermark placement.
     * @default 'left top'
     */
    position?: 'left top' | 'right top' | 'left bottom' | 'right bottom';
  };
  /**
   * Export a separate video file.
   * @default true
   */
  export_file?: boolean;
}

/** Audio settings for meeting recordings. */
interface RealtimeKitAudioConfig {
  /**
   * Audio codec. VP8/VP9 video automatically uses Vorbis audio, and the audio
   * codec cannot be changed.
   * @default 'AAC'
   */
  codec?: 'MP3' | 'AAC';
  /**
   * Audio channel layout.
   * @default 'stereo'
   */
  channel?: 'mono' | 'stereo';
  /**
   * Export a separate audio file.
   * @default true
   */
  export_file?: boolean;
}

/** Destination and authentication settings for external recording storage. */
interface RealtimeKitStorageConfigBase {
  /** Destination bucket name. */
  bucket: string;
  /**
   * Storage access key; required and nonempty except for Google Cloud Storage.
   * Not included in returned storage details.
   */
  access_key?: string;
  /** Secret key for the storage provider. Not included in returned details. */
  secret?: string;
  /** Storage region; required and nonempty except for Google Cloud Storage. */
  region?: string;
  /** Recording path relative to the bucket root. */
  path?: string;
  /** Authentication method for SFTP storage. */
  auth_method?: 'KEY' | 'PASSWORD';
  /** Destination SSH username for SFTP. */
  username?: string;
  /**
   * SFTP login password, or SSH private-key passphrase when using KEY.
   * Not included in returned storage details.
   */
  password?: string;
  /** Destination SSH hostname for SFTP. */
  host?: string;
  /** Destination SSH port for SFTP. */
  port?: number;
  /** SSH private key for SFTP key authentication. Not included in returned details. */
  private_key?: string;
}

/** Recording destination in Google Cloud Storage, AWS, Azure, DigitalOcean, or SFTP. */
export type RealtimeKitStorageConfig =
  | (RealtimeKitStorageConfigBase &
      (
        | { type: 'gcs' }
        | {
            type: 'aws' | 'azure' | 'digitalocean';
            access_key: string;
            region: string;
          }
        | ({
            type: 'sftp';
            access_key: string;
            region: string;
            username: string;
            host: string;
            port: number;
          } & (
            | { auth_method: 'KEY'; private_key: string }
            | { auth_method: 'PASSWORD'; password: string }
          ))
      ))
  | null;

/** Recording destination details, without access keys, secrets, passwords, or private keys. */
type RealtimeKitStorageConfigResponse =
  | (Omit<
      RealtimeKitStorageConfigBase,
      'access_key' | 'secret' | 'password' | 'private_key'
    > &
      (
        | { type: 'gcs' }
        | {
            type: 'aws' | 'azure' | 'digitalocean';
            region: string;
          }
        | {
            type: 'sftp';
            region: string;
            auth_method: 'KEY' | 'PASSWORD';
            username: string;
            host: string;
            port: number;
          }
      ))
  | null;

/** Controls uploading recordings to RealtimeKit's managed bucket. */
interface RealtimeKitBucketConfig {
  /**
   * Enable managed-bucket uploads. If false, recording download URLs and
   * their expiry are not generated.
   */
  enabled: boolean;
}

/** Live-streaming destination for a recording. */
interface RealtimeKitLivestreamingConfig {
  /** RTMP destination URL. */
  rtmp_url?: string;
}

/** Transcription and summary customization for a meeting. */
interface RealtimeKitAIConfig {
  /** Transcription options. */
  transcription?: RealtimeKitTranscriptionConfig;
  /** Summary options. */
  summarization?: RealtimeKitSummarizationConfig;
}

/** Meeting transcription settings. */
interface RealtimeKitTranscriptionConfig {
  /** Terms to recognize more accurately during transcription. */
  keywords?: string[];
  /**
   * Language used for transcription. If omitted, post-meeting transcription
   * detects the language automatically.
   */
  language?:
    | 'en-US'
    | 'en-IN'
    | 'de'
    | 'hi'
    | 'sv'
    | 'ru'
    | 'pl'
    | 'el'
    | 'fr'
    | 'nl';
  /**
   * Filter offensive language in transcripts.
   * @default false
   */
  profanity_filter?: boolean;
}

/** Meeting summarization settings. */
interface RealtimeKitSummarizationConfig {
  /**
   * Maximum words in the summary, between 150 and 1000.
   * @default 500
   */
  word_limit?: number;
  /**
   * Summary text format.
   * @default 'markdown'
   */
  text_format?: 'plain_text' | 'markdown';
  /**
   * Summary style.
   * @default 'general'
   */
  summary_type?:
    | 'general'
    | 'team_meeting'
    | 'sales_call'
    | 'client_check_in'
    | 'interview'
    | 'daily_standup'
    | 'one_on_one_meeting'
    | 'lecture'
    | 'code_review';
}

/**
 * The same shape with every field optional, at every level. Arrays are kept
 * as they are.
 */
type RealtimeKitDeepPartial<Shape> = Shape extends readonly unknown[]
  ? Shape
  : Shape extends object
    ? { [Key in keyof Shape]?: RealtimeKitDeepPartial<Shape[Key]> }
    : Shape;

/** Paging and search for listing presets. */
interface RealtimeKitListPresetsQuery {
  /**
   * Page number, starting at 1.
   * @default 1
   */
  page_no?: number;
  /**
   * Presets per page.
   * @default 25
   */
  per_page?: number;
  /** Only presets whose name contains this text. Case is ignored. */
  search?: string;
}

/** Video quality levels of a preset. */
type RealtimeKitPresetVideoQuality = 'hd' | 'vga' | 'qvga' | 'fhd' | 'uhd';

/** Whether a participant can produce a kind of media, or must ask first. */
type RealtimeKitPresetMediaPermission =
  | 'ALLOWED'
  | 'NOT_ALLOWED'
  | 'CAN_REQUEST';

/** Settings of a preset. */
interface RealtimeKitPresetOptions {
  /** Name of the preset. */
  name: string;
  /** Meeting type and media settings. */
  config: RealtimeKitPresetConfig;
  /** What a participant with this preset can do. */
  permissions: RealtimeKitPresetPermissions;
  /** Look of the meeting UI. */
  ui: RealtimeKitPresetUI;
}

/** Meeting type and media settings of a preset. */
interface RealtimeKitPresetConfig {
  /** Type of the meeting. */
  view_type: 'GROUP_CALL' | 'WEBINAR' | 'AUDIO_ROOM' | 'LIVESTREAM';
  /** Media settings, such as video quality. */
  media: {
    /** Audio quality settings. */
    audio?: {
      /** Enable stereo audio. */
      enable_stereo?: boolean;
      /** Enable high quality audio. */
      enable_high_bitrate?: boolean;
    };
    /** Settings for participant videos. */
    video: {
      /** Video quality of participants. */
      quality: RealtimeKitPresetVideoQuality;
      /** Frame rate of participant videos. */
      frame_rate: number;
      /**
       * Enable simulcast for participant videos.
       * @default false
       */
      simulcast?: boolean;
    };
    /** Settings for participant screen shares. */
    screenshare: {
      /** Quality of screen shares. */
      quality: RealtimeKitPresetVideoQuality;
      /** Frame rate of screen shares. */
      frame_rate: number;
    };
  };
  /** Maximum number of video streams that are visible on a device. */
  max_video_streams: {
    /** Maximum number of video streams visible on mobile devices. */
    mobile: number;
    /** Maximum number of video streams visible on desktop devices. */
    desktop: number;
  };
  /** Maximum number of screen shares that can be active at the same time. */
  max_screenshare_count: number;
  /** Livestream viewer quality levels. Each level is a whole number, 0 or more. */
  livestream_viewer_qualities?: number[] | null;
}

/** What a participant with a preset can do. */
interface RealtimeKitPresetPermissions {
  /** Whether the participant can accept waiting room requests. */
  accept_waiting_requests: boolean;
  transcription_enabled?: boolean;
  can_accept_production_requests: boolean;
  can_edit_display_name: boolean;
  /** Allows renaming the meeting for the current session. */
  can_edit_meeting_title?: boolean;
  can_spotlight: boolean;
  is_recorder?: boolean;
  /** Type of the recording peer. */
  recorder_type: 'RECORDER' | 'LIVESTREAMER' | 'NONE';
  disable_participant_audio: boolean;
  disable_participant_screensharing: boolean;
  disable_participant_video: boolean;
  kick_participant: boolean;
  pin_participant: boolean;
  can_record: boolean;
  can_livestream: boolean;
  /** Waiting room type. */
  waiting_room_type: 'SKIP' | 'ON_PRIVILEGED_USER_ENTRY' | 'SKIP_ON_ACCEPT';
  /** Plugin permissions. */
  plugins: {
    /** Can close plugins that are already open. */
    can_close: boolean;
    /** Can start plugins. */
    can_start: boolean;
    /** Can edit the plugin config. */
    can_edit_config: boolean;
    /** Plugin settings. Each key is the UUID of a plugin. */
    config: Record<
      string,
      {
        access_control?: 'FULL_ACCESS' | 'VIEW_ONLY';
        handles_view_only?: boolean;
      }
    >;
  };
  connected_meetings: {
    can_alter_connected_meetings: boolean;
    can_switch_connected_meetings: boolean;
    can_switch_to_parent_meeting: boolean;
  };
  /** Poll permissions. */
  polls: {
    /** Can create polls. */
    can_create: boolean;
    /** Can vote on polls. */
    can_vote: boolean;
    /** Can view polls. */
    can_view: boolean;
  };
  /** Media permissions. */
  media: {
    /** Video permissions. */
    video: {
      /** Can produce video. */
      can_produce: RealtimeKitPresetMediaPermission;
    };
    /** Audio permissions. */
    audio: {
      /** Can produce audio. */
      can_produce: RealtimeKitPresetMediaPermission;
    };
    /** Screen share permissions. */
    screenshare: {
      /** Can produce screen share video. */
      can_produce: RealtimeKitPresetMediaPermission;
    };
  };
  chat: {
    public: {
      /** Can send messages. */
      can_send: boolean;
      /** Can send text messages. */
      text: boolean;
      /** Can send file messages. */
      files: boolean;
    };
    private: {
      can_send: boolean;
      can_receive: boolean;
      text: boolean;
      files: boolean;
    };
  };
  /** Whether the participant is hidden from others. */
  hidden_participant: boolean;
  show_participant_list: boolean;
  can_change_participant_permissions: boolean;
  stage_enabled?: boolean;
  stage_access?: RealtimeKitPresetMediaPermission;
  accept_stage_requests?: boolean;
}

/** Look of the meeting UI for a preset. */
interface RealtimeKitPresetUI {
  design_tokens: {
    border_radius: 'sharp' | 'rounded' | 'extra-rounded' | 'circular';
    border_width: 'none' | 'thin' | 'fat';
    colors: {
      brand: {
        300: string;
        400: string;
        500: string;
        600: string;
        700: string;
      };
      background: {
        600: string;
        700: string;
        800: string;
        900: string;
        1000: string;
      };
      danger: string;
      success: string;
      text_on_brand: string;
      text: string;
      video_bg: string;
      warning: string;
    };
    font_family?: string;
    google_font?: string;
    /** URL of the logo, or an empty string. */
    logo?: string;
    /** Must be greater than 0. */
    spacing_base: number;
    theme: 'darkest' | 'dark' | 'light';
  };
}

/** Preset fields to change. Fields that are left out keep their value. */
type RealtimeKitUpdatePresetOptions =
  RealtimeKitDeepPartial<RealtimeKitPresetOptions>;

/** Preset details, without methods. */
interface RealtimeKitPresetDetails extends RealtimeKitPresetOptions {
  /** Unique identifier of the preset. */
  readonly id: string;
  /** When the preset was created, as an ISO date-time string. */
  readonly created_at: string;
  /** When the preset was last updated, as an ISO date-time string. */
  readonly updated_at: string;
}

/** A preset in the list of presets. It has no settings. */
interface RealtimeKitPresetSummary {
  /** Unique identifier of the preset. */
  id: string;
  /** Name of the preset. */
  name: string;
  /** When the preset was created, as an ISO date-time string. */
  created_at: string;
  /** When the preset was last updated, as an ISO date-time string. */
  updated_at: string;
}

/**
 * Preset details from when the preset was created or loaded, along with
 * methods for this preset. The details do not change when you call update()
 * or replace(). Those methods return the new details.
 * Use `using` to release the preset handle when finished.
 */
interface RealtimeKitPreset extends RealtimeKitPresetDetails, Disposable {
  /** Changes some fields of this preset and returns the new details. */
  update(
    options: RealtimeKitUpdatePresetOptions
  ): Promise<RealtimeKitPresetDetails>;
  /** Replaces all settings of this preset and returns the new details. */
  replace(options: RealtimeKitPresetOptions): Promise<RealtimeKitPresetDetails>;
  /** Deletes this preset and returns the deleted preset. */
  delete(): Promise<RealtimeKitPresetDetails>;
}

/** Status of a recording. */
type RealtimeKitRecordingStatus =
  | 'INVOKED'
  | 'RECORDING'
  | 'UPLOADING'
  | 'UPLOADED'
  | 'ERRORED'
  | 'PAUSED';

/** Paging and filters for listing recordings. */
interface RealtimeKitListRecordingsQuery {
  /** Page number, starting at 1. */
  page_no?: number;
  /** Recordings per page. */
  per_page?: number;
  /** Only recordings of this meeting. */
  meeting_id?: string;
  /** Only recordings of this session. */
  session_id?: string;
  /**
   * Only recordings whose ID, meeting ID, or meeting title contains this
   * text. Case is ignored.
   */
  search?: string;
  /** Field to sort by. */
  sort_by?: 'invokedTime';
  /**
   * Sort direction.
   * @default 'DESC'
   */
  sort_order?: 'ASC' | 'DESC';
  /**
   * If true, only recordings whose download URL has expired. If false, only
   * recordings whose download URL has not expired.
   */
  expired?: boolean;
  /** Only recordings invoked at or after this ISO date-time string. */
  start_time?: string;
  /** Only recordings invoked at or before this ISO date-time string. */
  end_time?: string;
  /**
   * Only recordings with this status. To filter by more than one status,
   * separate them with commas, such as 'RECORDING,PAUSED'.
   */
  status?: string;
}

/** Why a recording was started or stopped, and by whom. */
interface RealtimeKitRecordingReason {
  /** The reason, such as API_CALL or RECORD_ON_START. */
  reason: string;
  /** Who started or stopped the recording. */
  caller?: {
    /** ORGANIZATION for the app, or USER for a participant. */
    type: string;
  };
}

/** Recording details, without methods. */
interface RealtimeKitRecordingDetails {
  /** Unique identifier of the recording. */
  readonly id: string;
  /** ID of the meeting that was recorded. */
  meeting_id: string;
  /** URL where the recording can be downloaded. */
  download_url?: string | null;
  /** When the download URL expires, as an ISO date-time string. */
  download_url_expiry?: string | null;
  /** URL where the separate audio recording can be downloaded. */
  audio_download_url?: string | null;
  /** File size of the recording, in bytes. */
  file_size?: number | null;
  /** ID of the session that was recorded. */
  session_id?: string | null;
  /** File name of the recording. */
  output_file_name?: string;
  /** Current status of the recording. */
  status: RealtimeKitRecordingStatus;
  /** When the recording was invoked, as an ISO date-time string. */
  invoked_time: string;
  /** When the recording started, as an ISO date-time string. */
  started_time?: string | null;
  /** When the recording stopped, as an ISO date-time string. */
  stopped_time?: string | null;
  /** Total recording time in seconds. */
  recording_duration?: number | null;
  /** Meeting that was recorded. */
  meeting?: RealtimeKitMeetingDetails;
  /** Storage destination of the recording. Access keys and secrets are not included. */
  storage_config?: RealtimeKitStorageConfigResponse;
  /** Why the recording was started. */
  start_reason?: RealtimeKitRecordingReason | null;
  /** Why the recording was stopped. */
  stop_reason?: RealtimeKitRecordingReason | null;
}

/**
 * Recording details from when the recording was started or loaded, along with
 * methods for this recording. The details do not change when you call
 * pause(), resume(), or stop(). Those methods return the new details.
 * Use `using` to release the recording handle when finished.
 */
interface RealtimeKitRecording extends RealtimeKitRecordingDetails, Disposable {
  /** Pauses this recording and returns the new details. */
  pause(): Promise<RealtimeKitRecordingDetails>;
  /** Resumes this recording and returns the new details. */
  resume(): Promise<RealtimeKitRecordingDetails>;
  /** Stops this recording and returns the new details. */
  stop(): Promise<RealtimeKitRecordingDetails>;
}

/** Settings for recording a meeting. */
interface RealtimeKitStartRecordingOptions {
  /** Maximum recording duration in seconds, between 60 and 86400. */
  max_seconds?: number;
  /** Storage destination and credentials for uploading the recording. */
  storage_config?: NonNullable<RealtimeKitStorageConfig>;
  /** Recorded video encoding, dimensions, and watermark settings. */
  video_config?: RealtimeKitVideoConfig;
  /**
   * Recorded audio encoding and channel settings. An audio codec cannot be
   * set when the video codec is VP8 or VP9.
   */
  audio_config?: RealtimeKitAudioConfig;
  /** RTMP destination for live-streaming the recording. */
  rtmp_out_config?: RealtimeKitLivestreamingConfig;
  /**
   * Prefix added to the recording file name. Only letters, digits,
   * underscores, hyphens, and spaces.
   */
  file_name_prefix?: string;
  /** URL of a custom page to record in place of the meeting. */
  url?: string;
  /** Whether the recording is uploaded to RealtimeKit's bucket. */
  realtimekit_bucket_config?: RealtimeKitBucketConfig;
  /** Adds timed metadata to the recording. */
  interactive_config?: {
    /** The metadata is added as ID3 tags. */
    type: 'ID3';
  };
  /**
   * Allow this recording to run at the same time as other recordings of the
   * meeting.
   * @default false
   */
  allow_multiple_recordings?: boolean;
}

/** Settings for recording the audio tracks of a meeting. */
interface RealtimeKitStartTrackRecordingOptions {
  /**
   * Audio layers to record. Each key is a layer name. If left out, the audio
   * of all participants is recorded with the default file name prefix.
   */
  layers?: Record<
    string,
    {
      /**
       * Media kind to record.
       * @default 'audio'
       */
      media_kind?: 'audio';
      /**
       * Prefix for the files of this layer. Only letters, digits,
       * underscores, hyphens, and spaces.
       */
      file_name_prefix?: string;
    }
  >;
  /** IDs of the users to record, 1 to 100 entries. */
  user_ids?: string[];
}

/** Result of starting a track recording. */
interface RealtimeKitTrackRecordingResult {
  /** The track recording that was started. */
  recording: {
    /** Unique identifier of the recording. */
    id: string;
    /** Current status of the recording. */
    status: RealtimeKitRecordingStatus;
    /** File name pattern of the recorded tracks. */
    output_file_name?: string;
  };
}

/** Events that a webhook can be triggered by. */
type RealtimeKitWebhookEvent =
  | 'meeting.started'
  | 'meeting.ended'
  | 'meeting.participantJoined'
  | 'meeting.participantLeft'
  | 'meeting.chatSynced'
  | 'recording.statusUpdate'
  | 'livestreaming.statusUpdate'
  | 'meeting.transcript'
  | 'meeting.summary';

/** Settings of a webhook. */
interface RealtimeKitWebhookOptions {
  /** Name of the webhook. */
  name: string;
  /** Public http or https URL that the webhook sends events to. */
  url: string;
  /** Events that trigger the webhook. At least one. */
  events: RealtimeKitWebhookEvent[];
  /**
   * Whether the webhook is active.
   * @default true
   */
  enabled?: boolean;
}

/** Webhook fields to change. Fields that are left out keep their value. */
type RealtimeKitUpdateWebhookOptions = Partial<RealtimeKitWebhookOptions>;

/** Webhook details, without methods. */
interface RealtimeKitWebhookDetails {
  /** Unique identifier of the webhook. */
  readonly id: string;
  /** Name of the webhook. */
  name?: string;
  /** URL that the webhook sends events to. */
  url: string;
  /** Events that trigger the webhook. */
  events: RealtimeKitWebhookEvent[];
  /** Whether the webhook is active. */
  enabled: boolean;
  /** When the webhook was created, as an ISO date-time string. */
  readonly created_at: string;
  /** When the webhook was last updated, as an ISO date-time string. */
  readonly updated_at: string;
}

/** Result of deleting a webhook. */
interface RealtimeKitDeletedWebhook {
  success: boolean;
  data: {
    webhook: {
      /** ID of the deleted webhook. */
      id: string;
    };
  };
}

/**
 * Webhook details from when the webhook was created or loaded, along with
 * methods for this webhook. The details do not change when you call update()
 * or replace(). Those methods return the new details.
 * Use `using` to release the webhook handle when finished.
 */
interface RealtimeKitWebhook extends RealtimeKitWebhookDetails, Disposable {
  /** Changes some fields of this webhook and returns the new details. */
  update(
    options: RealtimeKitUpdateWebhookOptions
  ): Promise<RealtimeKitWebhookDetails>;
  /**
   * Replaces the settings of this webhook and returns the new details. If
   * `enabled` is left out, the webhook is enabled.
   */
  replace(
    options: RealtimeKitWebhookOptions
  ): Promise<RealtimeKitWebhookDetails>;
  /** Deletes this webhook and its delivery logs. */
  delete(): Promise<RealtimeKitDeletedWebhook>;
}

/** Date range for session and recording statistics. */
interface RealtimeKitSessionRecordingAnalyticsQuery {
  /** First day of the range, such as 2022-09-01. Defaults to 30 days ago. */
  start_date?: string;
  /** Last day of the range, such as 2022-09-22. Defaults to now. */
  end_date?: string;
}

/** Session and recording statistics of an app. */
interface RealtimeKitSessionRecordingAnalytics {
  /** Session statistics for the date range. */
  session_stats: {
    /** Total number of sessions. */
    sessions_count: number;
    /** Total session minutes. */
    sessions_minutes_consumed: number;
    /** Session statistics for each day. */
    day_stats: {
      /** The day. */
      day: string;
      /** Number of sessions on this day. */
      total_sessions: number;
      /** Session minutes on this day. */
      total_session_minutes: number;
    }[];
  };
  /** Recording statistics for the date range. */
  recording_stats: {
    /** Total number of recordings. */
    recording_count: number;
    /** Total recording minutes. */
    recording_minutes_consumed: number;
    /** Recording statistics for each day. */
    day_stats: {
      /** The day. */
      day: string;
      /** Number of recordings on this day. */
      total_recordings: number;
      /** Recording minutes on this day. */
      total_recording_minutes: number;
    }[];
  };
}

/** Filters for livestream statistics. */
interface RealtimeKitLivestreamAnalyticsQuery {
  /** Filters for the livestream statistics. */
  filters?: string;
}

/** Livestream statistics of an app. */
interface RealtimeKitLivestreamAnalytics {
  /** Number of livestreams. */
  count: number;
  /** Total time, in seconds, for which the livestreams received input. */
  total_ingest_seconds: number;
  /** Total time, in seconds, for which viewers watched the livestreams. */
  total_viewer_seconds: number;
}

/** Livestream statistics of an app for one day. */
interface RealtimeKitLivestreamDayAnalytics extends RealtimeKitLivestreamAnalytics {
  /** The day. */
  date: string | null;
}

/** Options for getting a session. */
interface RealtimeKitGetSessionQuery {
  /**
   * Set to true to include the breakout rooms of the session. To leave them
   * out, leave this key out.
   */
  include_breakout_rooms?: true;
}

/** Paging and filters for listing sessions. */
interface RealtimeKitListSessionsQuery {
  /**
   * Page number, starting at 1.
   * @default 1
   */
  page_no?: number;
  /**
   * Sessions per page, between 1 and 200.
   * @default 25
   */
  per_page?: number;
  /** Only sessions whose ID or meeting title contains this text. Case is ignored. */
  search?: string;
  /**
   * Field to sort by.
   * @default 'createdAt'
   */
  sort_by?: 'createdAt' | 'minutesConsumed';
  /**
   * Sort direction.
   * @default 'DESC'
   */
  sort_order?: 'ASC' | 'DESC';
  /** Only sessions that started at or after this ISO date-time string. */
  start_time?: string;
  /**
   * Only sessions that ended at or before this ISO date-time string. A live
   * session is included if it started at or before this time.
   */
  end_time?: string;
  /**
   * Only sessions whose number of participants is in this range, written as
   * `minimum:maximum`, such as '1:10'.
   */
  participants?: string;
  /** Only sessions with this status. */
  status?: 'LIVE' | 'ENDED';
  /** Only sessions of the meeting with this ID. */
  associated_id?: string;
}

/** Session details, without methods. */
interface RealtimeKitSessionDetails {
  /** Unique identifier of the session. */
  readonly id: string;
  /** ID of the meeting that the session belongs to. */
  associated_id: string;
  /** Title of the meeting that the session belongs to. */
  meeting_display_name?: string | null;
  /** Type of the session. */
  type: 'meeting' | 'livestream' | 'participant';
  /** Current status of the session. */
  status: 'LIVE' | 'ENDED';
  /** Number of participants that are in the session now. */
  live_participants: number;
  /** Highest number of participants that were in the session at the same time. */
  max_concurrent_participants: number;
  /** Minutes consumed since the session started. */
  minutes_consumed: number;
  /** ID of the app that hosted the session. */
  organization_id: string;
  /** When the session started, as an ISO date-time string. */
  started_at: string;
  /** When the session ended, as an ISO date-time string. */
  ended_at?: string | null;
  /** When the session was created, as an ISO date-time string. */
  readonly created_at: string;
  /** When the session was last updated, as an ISO date-time string. */
  readonly updated_at: string;
  /** Breakout rooms of the session. Only included when asked for. */
  breakout_rooms?: RealtimeKitSessionDetails[];
}

/** One page of the list of sessions. */
interface RealtimeKitSessionsPage {
  data: {
    /** Sessions on this page. */
    sessions: RealtimeKitSessionDetails[];
  };
  /** Where this page is in the full list. */
  paging: RealtimeKitPaging;
}

/** Paging and filters for listing the participants of a session. */
interface RealtimeKitListSessionParticipantsQuery {
  /**
   * Page number, starting at 1.
   * @default 1
   */
  page_no?: number;
  /**
   * Participants per page, between 1 and 200.
   * @default 25
   */
  per_page?: number;
  /**
   * Only participants whose ID, custom participant ID, or display name
   * contains this text. Case is ignored.
   */
  search?: string;
  /**
   * Sort direction. The list is sorted by the time the participant joined.
   * @default 'DESC'
   */
  sort_order?: 'ASC' | 'DESC';
  /**
   * Set to true to include the peer events of each participant. To leave them
   * out, leave this key out.
   */
  include_peer_events?: true;
  /**
   * For a session with breakout rooms: `raw` gives the duration in this
   * session only, `consolidated` adds the durations in the breakout rooms.
   * @default 'raw'
   */
  view?: 'raw' | 'consolidated';
}

/** Options for getting a participant of a session. */
interface RealtimeKitGetSessionParticipantQuery {
  /**
   * Set to true to include the peer events of the participant. To leave them
   * out, leave this key out.
   */
  include_peer_events?: true;
}

/** A connection event of a participant's peer. */
interface RealtimeKitPeerEvent {
  /** Unique identifier of the peer event. */
  id: string;
  /** ID of the peer that the event belongs to. */
  peer_id: string;
  /** ID of the session that the event belongs to. */
  session_id?: string | null;
  /** ID of the participant that the event belongs to. */
  participant_id?: string | null;
  /** Name of the event. */
  event_name: 'PEER_CREATED' | 'PEER_JOINING' | 'PEER_LEAVING';
  /** View type of the preset of the peer. */
  preset_view_type?:
    | 'GROUP_CALL'
    | 'WEBINAR'
    | 'AUDIO_ROOM'
    | 'LIVESTREAM'
    | 'CHAT'
    | null;
  /** Minutes consumed for this event. */
  minutes_consumed: number;
  /** ID of the socket session of the event. */
  socket_session_id?: string | null;
  /** When the event was created, as an ISO date-time string. */
  created_at: string;
  /** When the event was last updated, as an ISO date-time string. */
  updated_at: string;
}

/** Details of a participant of a session. */
interface RealtimeKitSessionParticipantDetails {
  /** Unique identifier of the participant in the session. */
  id: string;
  /** ID of the session. */
  session_id?: string;
  /** User ID of the participant. */
  user_id: string;
  /** The identifier you provided when you added the participant to the meeting. */
  custom_participant_id?: string | null;
  /** Display name of the participant when they joined the session. */
  display_name?: string | null;
  /** Name of the preset of the participant. */
  role?: string | null;
  /** When the participant joined the session, as an ISO date-time string. */
  joined_at: string;
  /** When the participant left the session, as an ISO date-time string. */
  left_at?: string | null;
  /** Minutes for which the participant was in the session. */
  duration?: number | null;
  /** When the participant was created, as an ISO date-time string. */
  created_at: string;
  /** When the participant was last updated, as an ISO date-time string. */
  updated_at: string;
  /** Peer events of the participant. Only included when asked for. */
  peer_events?: RealtimeKitPeerEvent[];
}

/** A participant in the list of participants of a session. */
interface RealtimeKitSessionParticipant extends RealtimeKitSessionParticipantDetails {
  /** Name of the preset of the participant. The same value as `role`. */
  preset_name?: string | null;
}

/** One page of the list of participants of a session. */
interface RealtimeKitSessionParticipantsPage {
  data: {
    /** Participants on this page. */
    participants: RealtimeKitSessionParticipant[];
  };
  /** Where this page is in the full list. */
  paging: RealtimeKitPaging;
}

/** Result of getting a participant of a session. */
interface RealtimeKitSessionParticipantResult {
  participant: RealtimeKitSessionParticipantDetails;
}

/** Download link for the chat messages of a session. */
interface RealtimeKitSessionChat {
  /** URL where the chat messages can be downloaded as a CSV file. */
  chat_download_url: string;
  /** When the download URL expires, as an ISO date-time string. */
  chat_download_url_expiry: string;
}

/** Options for getting the transcript of a session. */
interface RealtimeKitSessionTranscriptQuery {
  /**
   * File format of the transcript.
   * @default 'CSV'
   */
  format?: 'SRT' | 'VTT' | 'JSON' | 'CSV';
}

/** Download link for the transcript of a session. */
interface RealtimeKitSessionTranscript {
  /** ID of the session. */
  session_id: string;
  /** URL where the transcript can be downloaded. */
  transcript_download_url: string;
  /** When the download URL expires. */
  transcript_download_url_expiry: string;
}

/** Download link for the summary of a session. */
interface RealtimeKitSessionSummary {
  /** ID of the session. */
  session_id: string;
  /** URL where the summary can be downloaded. */
  summary_download_url: string;
  /** When the download URL expires. */
  summary_download_url_expiry: string;
}

/** Result of asking for a summary of a session to be generated. */
interface RealtimeKitGenerateSummaryResult {
  /** ID of the session. */
  session_id: string;
  /** Status of the summary generation. */
  status: string;
}

/** Parts of a peer report. */
type RealtimeKitPeerReportFilter =
  | 'device_info'
  | 'ip_information'
  | 'precall_network_information'
  | 'events'
  | 'quality_stats';

/** Options for getting a peer report. */
interface RealtimeKitPeerReportQuery {
  /** ID of the session that the peer was in. */
  session_id?: string;
  /**
   * Set to true to include the peer events of the participant. To leave them
   * out, leave this key out.
   */
  include_peer_events?: true;
  /** Only this part of the peer report. */
  filters?: RealtimeKitPeerReportFilter;
}

/** A media device: a camera, a microphone, or a speaker. */
interface RealtimeKitPeerReportDevice {
  /** ID of the device. */
  device_id?: string;
  /** Kind of device, such as audioinput or videoinput. */
  kind?: string;
  /** Human-readable label of the device. */
  label?: string;
}

/** A change to the set of available devices at a point in time. */
interface RealtimeKitPeerReportDeviceUpdate {
  /** When the devices changed. */
  timestamp?: string;
  /** Devices that became available. */
  added?: RealtimeKitPeerReportDevice[];
  /** Devices that became unavailable. */
  removed?: RealtimeKitPeerReportDevice[];
}

/** An event recorded during the connection of a peer. */
interface RealtimeKitPeerReportEvent {
  /** Name of the event. */
  name?: string;
  /** When the event occurred. */
  timestamp?: string;
  /**
   * Metadata of the event. The keys are different for each event name, so
   * they cannot be listed here.
   */
  metadata?: Record<string, string | number | boolean | null>;
}

/** ICE candidate pair statistics of a transport. */
interface RealtimeKitPeerReportCandidatePair {
  nominated?: boolean;
  current_round_trip_time?: number;
  total_round_trip_time?: number;
  bytes_sent?: number;
  bytes_received?: number;
  bytes_discarded_on_send?: number;
  packets_sent?: number;
  packets_received?: number;
  packets_discarded_on_send?: number;
  available_outgoing_bitrate?: number;
  available_incoming_bitrate?: number;
  /** When the last packet was received, in milliseconds since the Unix epoch. */
  last_packet_received_timestamp?: number;
  /** When the last packet was sent, in milliseconds since the Unix epoch. */
  last_packet_sent_timestamp?: number;
  local_candidate_id?: string;
  local_candidate_type?: string;
  local_candidate_address?: string;
  local_candidate_port?: number;
  local_candidate_related_address?: string;
  local_candidate_related_port?: number;
  local_candidate_url?: string;
  local_candidate_protocol?: string;
  local_candidate_network_type?: string;
  remote_candidate_id?: string;
  remote_candidate_type?: string;
  remote_candidate_address?: string;
  remote_candidate_port?: number;
  remote_candidate_url?: string;
  remote_candidate_protocol?: string;
}

/** Device, browser, network, and event information of a peer. */
interface RealtimeKitPeerReportMetadata {
  device_info?: {
    cpus?: number;
    os?: string;
    os_version?: string;
    is_mobile?: boolean;
  };
  sdk_name?: string;
  sdk_version?: string;
  sdk_type?: string;
  room_view_type?: string;
  browser_metadata?: {
    browser?: string;
    engine?: string;
    browser_version?: string;
    user_agent?: string;
    webgl_support?: boolean | null;
  };
  native_metadata?: {
    audio_encoder?: string;
    video_encoder?: string;
  };
  pc_metadata?: {
    effective_network_type?: string;
    reflexive_connectivity?: boolean;
    relay_connectivity?: boolean;
    turn_connectivity?: boolean;
    sdp?: string[];
    timestamp?: string;
  }[];
  /** Events recorded during the connection of the peer. */
  events?: RealtimeKitPeerReportEvent[];
  audio_devices_updates?: RealtimeKitPeerReportDeviceUpdate[];
  video_devices_updates?: RealtimeKitPeerReportDeviceUpdate[];
  speaker_devices_updates?: RealtimeKitPeerReportDeviceUpdate[];
  selected_device_updates?: {
    timestamp?: string;
    device?: RealtimeKitPeerReportDevice;
  }[];
  ip_information?: {
    city?: string;
    country?: string;
    timezone?: string;
    region?: string;
    ipv4?: string;
    org?: string;
    asn?: {
      asn?: string;
      name?: string;
      domain?: string;
      route?: string;
      type?: string;
    };
  };
  candidate_pairs?: {
    producing_transport?: RealtimeKitPeerReportCandidatePair[];
    consuming_transport?: RealtimeKitPeerReportCandidatePair[];
  };
}

/** Statistics of audio that a peer received, at a point in time. */
interface RealtimeKitPeerReportAudioConsumerStats {
  mos_quality?: number;
  timestamp?: string;
  jitter_buffer_delay?: number;
  jitter_buffer_emitted_count?: number;
  concealment_events?: number;
  packets_lost?: number;
  jitter?: number;
  packets_received?: number;
  bytes_received?: number;
  consumer_id?: string;
  producer_id?: string;
  peer_id?: string;
  ssrc?: number;
  mid?: string;
}

/** Statistics of video that a peer received, at a point in time. */
interface RealtimeKitPeerReportVideoConsumerStats {
  mos_quality?: number;
  timestamp?: string;
  frame_width?: number;
  frame_height?: number;
  frames_decoded?: number;
  key_frames_decoded?: number;
  fir_count?: number;
  frames_dropped?: number;
  frames_per_second?: number;
  packets_lost?: number;
  jitter?: number;
  jitter_buffer_delay?: number;
  jitter_buffer_emitted_count?: number;
  packets_received?: number;
  bytes_received?: number;
  consumer_id?: string;
  producer_id?: string;
  peer_id?: string;
  ssrc?: number;
  mid?: string;
}

/** Statistics of audio that a peer sent, at a point in time. */
interface RealtimeKitPeerReportAudioProducerStats {
  mos_quality?: number;
  timestamp?: string;
  packets_lost?: number;
  jitter?: number;
  rtt?: number;
  packets_sent?: number;
  bytes_sent?: number;
  producer_id?: string;
  ssrc?: number;
  mid?: string;
}

/** Statistics of video that a peer sent, at a point in time. */
interface RealtimeKitPeerReportVideoProducerStats {
  mos_quality?: number;
  timestamp?: string;
  frame_width?: number;
  frame_height?: number;
  frames_per_second?: number;
  frames_encoded?: number;
  key_frames_encoded?: number;
  pli_count?: number;
  fir_count?: number;
  rtt?: number;
  packets_lost?: number;
  jitter?: number;
  packets_sent?: number;
  bytes_sent?: number;
  producer_id?: string;
  ssrc?: number;
  mid?: string;
  quality_limitation_reason?: 'cpu' | 'bandwidth' | 'none' | 'other';
  quality_limitation_resolution_changes?: number;
  quality_limitation_durations?: {
    other?: number;
    cpu?: number;
    bandwidth?: number;
    none?: number;
  };
}

/** Average and percentiles of a statistic. */
interface RealtimeKitPeerReportPercentiles {
  avg?: number;
  p50?: number;
  p75?: number;
  p90?: number;
}

/** Summary of packet loss over the whole connection. */
interface RealtimeKitPeerReportPacketLoss {
  avg?: number;
  '50_or_greater_event_fraction'?: number;
  '25_or_greater_event_fraction'?: number;
  '10_or_greater_event_fraction'?: number;
  '5_or_greater_event_fraction'?: number;
}

/** Summary of a delay over the whole connection, with thresholds in milliseconds. */
interface RealtimeKitPeerReportLatency {
  avg?: number;
  '500ms_or_greater_event_fraction'?: number;
  '250ms_or_greater_event_fraction'?: number;
  '100ms_or_greater_event_fraction'?: number;
}

/** Summary of the video that a peer received over the whole connection. */
interface RealtimeKitPeerReportVideoConsumerSummary {
  frame_width?: RealtimeKitPeerReportPercentiles;
  frame_per_second?: RealtimeKitPeerReportPercentiles;
  packet_loss?: RealtimeKitPeerReportPacketLoss;
  quality_mos?: RealtimeKitPeerReportPercentiles;
  jitter_buffer_delay?: RealtimeKitPeerReportLatency;
  key_frames_decoded_fraction?: number;
  issues?: {
    lag_fraction?: number;
    poor_resolution_fraction?: number;
    no_video_fraction?: number;
  };
}

/** Summary of the video that a peer sent over the whole connection. */
interface RealtimeKitPeerReportVideoProducerSummary {
  frame_width?: RealtimeKitPeerReportPercentiles;
  frame_per_second?: RealtimeKitPeerReportPercentiles;
  packet_loss?: RealtimeKitPeerReportPacketLoss;
  rtt?: RealtimeKitPeerReportLatency;
  quality_mos?: RealtimeKitPeerReportPercentiles;
  key_frames_encoded_fraction?: number;
  high_negative_feedback_fraction?: number;
  issues?: {
    poor_resolution_fraction?: number;
    no_video_fraction?: number;
    quality_limitation_fraction?: number;
    cpu_quality_limitation_fraction?: number;
    bandwidth_quality_limitation_fraction?: number;
  };
}

/** Summary of the audio that a peer received over the whole connection. */
interface RealtimeKitPeerReportAudioConsumerSummary {
  packet_loss?: RealtimeKitPeerReportPacketLoss;
  quality_mos?: RealtimeKitPeerReportPercentiles;
  jitter_buffer_delay?: RealtimeKitPeerReportLatency;
}

/** Summary of the audio that a peer sent over the whole connection. */
interface RealtimeKitPeerReportAudioProducerSummary {
  packet_loss?: RealtimeKitPeerReportPacketLoss;
  quality_mos?: RealtimeKitPeerReportPercentiles;
  rtt?: RealtimeKitPeerReportLatency;
}

/** Audio, video, and screen share quality statistics of a peer. */
interface RealtimeKitPeerReportQuality {
  video_consumer?: RealtimeKitPeerReportVideoConsumerStats[];
  audio_consumer?: RealtimeKitPeerReportAudioConsumerStats[];
  screenshare_video_consumer?: RealtimeKitPeerReportVideoConsumerStats[];
  screenshare_audio_consumer?: RealtimeKitPeerReportAudioConsumerStats[];
  video_producer?: RealtimeKitPeerReportVideoProducerStats[];
  audio_producer?: RealtimeKitPeerReportAudioProducerStats[];
  screenshare_video_producer?: RealtimeKitPeerReportVideoProducerStats[];
  screenshare_audio_producer?: RealtimeKitPeerReportAudioProducerStats[];
  video_consumer_cumulative?: RealtimeKitPeerReportVideoConsumerSummary;
  audio_consumer_cumulative?: RealtimeKitPeerReportAudioConsumerSummary;
  screenshare_video_consumer_cumulative?: RealtimeKitPeerReportVideoConsumerSummary;
  screenshare_audio_consumer_cumulative?: RealtimeKitPeerReportAudioConsumerSummary;
  video_producer_cumulative?: RealtimeKitPeerReportVideoProducerSummary;
  audio_producer_cumulative?: RealtimeKitPeerReportAudioProducerSummary;
  screenshare_video_producer_cumulative?: RealtimeKitPeerReportVideoProducerSummary;
  screenshare_audio_producer_cumulative?: RealtimeKitPeerReportAudioProducerSummary;
}

/** Call statistics report of a peer. */
interface RealtimeKitPeerReport {
  /** Device, browser, network, and event information of the peer. */
  metadata?: RealtimeKitPeerReportMetadata;
  /** Audio, video, and screen share quality statistics of the peer. */
  quality?: RealtimeKitPeerReportQuality;
}

/** Result of getting a peer report. */
interface RealtimeKitPeerReportResult {
  /** The participant that the peer belongs to. */
  participant: RealtimeKitSessionParticipantDetails & {
    /** Call statistics report of the peer. */
    peer_report?: RealtimeKitPeerReport;
  };
}

/**
 * Session details from when the session was loaded, along with methods for
 * this session.
 * Use `using` to release the session handle when finished.
 */
interface RealtimeKitSession extends RealtimeKitSessionDetails, Disposable {
  /** Lists the participants of this session, one page at a time. */
  listParticipants(
    query?: RealtimeKitListSessionParticipantsQuery
  ): Promise<RealtimeKitSessionParticipantsPage>;
  /** Gets a participant of this session. */
  getParticipantById(
    participantId: string,
    query?: RealtimeKitGetSessionParticipantQuery
  ): Promise<RealtimeKitSessionParticipantResult>;
  /** Gets a link to download the chat messages of this session. */
  getChat(): Promise<RealtimeKitSessionChat>;
  /** Gets a link to download the transcript of this session. */
  getTranscript(
    query?: RealtimeKitSessionTranscriptQuery
  ): Promise<RealtimeKitSessionTranscript>;
  /** Gets a link to download the summary of this session. */
  getSummary(): Promise<RealtimeKitSessionSummary>;
  /** Starts generating a summary of the transcript of this session. */
  generateSummary(): Promise<RealtimeKitGenerateSummaryResult>;
  /**
   * Gets a session participant by the ID of their peer, with the call
   * statistics report of that peer. The report is not limited to this
   * session. To get the report for one session, pass `session_id` in `query`.
   */
  getPeerReport(
    peerId: string,
    query?: RealtimeKitPeerReportQuery
  ): Promise<RealtimeKitPeerReportResult>;
}

/** Participants to kick from or mute in a live session. */
interface RealtimeKitActiveSessionParticipantsOptions {
  /**
   * IDs of the participants, as returned when the participants were added to
   * the meeting. At least one.
   */
  participant_ids: string[];
}

/** Result of kicking or muting participants of a live session. */
interface RealtimeKitActiveSessionParticipantsResult<
  Action extends 'kick' | 'mute',
> {
  /** The action that was requested. */
  action: Action;
  /** Participants that the action was requested for. */
  participants: {
    /** ID of the participant. */
    id: string;
  }[];
}

/** Result of kicking all participants of a live session. */
interface RealtimeKitKickAllParticipantsResult {
  action: 'kick-all';
  /** Number of connections that were in the session when it was ended. */
  kicked_participants_count: number;
}

/** Options for muting all participants of a live session. */
interface RealtimeKitMuteAllParticipantsOptions {
  /**
   * @deprecated This field is ignored. Muted participants can unmute
   * themselves if their preset allows them to produce audio.
   */
  allow_unmute?: boolean;
}

/** Result of muting all participants of a live session. */
interface RealtimeKitMuteAllParticipantsResult {
  action: 'mute-all';
  /** Number of connections whose microphone was muted by this call. */
  muted_participants_count: number;
}

/** Settings for creating a poll in a live session. */
interface RealtimeKitCreatePollOptions {
  /** Question of the poll. */
  question: string;
  /** Answer options for the question. */
  options: string[];
  /**
   * Whether the voters of the poll are anonymous.
   * @default false
   */
  anonymous?: boolean;
  /**
   * Whether the votes are hidden from a participant until they vote.
   * @default false
   */
  hide_votes?: boolean;
}

/** Result of creating a poll in a live session. */
interface RealtimeKitCreatePollResult {
  action: string;
  /** The poll that was created. */
  poll: {
    /** Unique identifier of the poll. */
    id: string;
    /** Question of the poll. */
    question: string;
    /** Answer options of the poll. */
    options: {
      /** Text of the answer option. */
      text: string;
      /** Number of votes for the answer option. */
      count: number;
    }[];
    /** Whether the voters of the poll are anonymous. */
    anonymous?: boolean;
    /** Whether the votes are hidden from a participant until they vote. */
    hide_votes?: boolean;
    /** Who created the poll. */
    created_by?: string;
  };
}

/**
 * Details of the live session of a meeting, along with the session methods
 * and methods that act on the participants who are in the session now.
 * Use `using` to release the session handle when finished.
 */
interface RealtimeKitActiveSession extends RealtimeKitSession {
  /** Removes the given participants from the live session. */
  kickParticipants(
    options: RealtimeKitActiveSessionParticipantsOptions
  ): Promise<RealtimeKitActiveSessionParticipantsResult<'kick'>>;
  /** Removes all participants from the live session. */
  kickAllParticipants(): Promise<RealtimeKitKickAllParticipantsResult>;
  /** Mutes the given participants in the live session. */
  muteParticipants(
    options: RealtimeKitActiveSessionParticipantsOptions
  ): Promise<RealtimeKitActiveSessionParticipantsResult<'mute'>>;
  /** Mutes all participants in the live session. */
  muteAllParticipants(
    options?: RealtimeKitMuteAllParticipantsOptions
  ): Promise<RealtimeKitMuteAllParticipantsResult>;
  /** Creates a poll in the live session. */
  createPoll(
    options: RealtimeKitCreatePollOptions
  ): Promise<RealtimeKitCreatePollResult>;
}
