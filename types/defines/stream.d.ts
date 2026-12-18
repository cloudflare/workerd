/**
 * Binding entrypoint for Cloudflare Stream.
 *
 * Usage:
 * - Binding-level operations:
 *   `await env.STREAM.upload`
 *   `await env.STREAM.createDirectUpload`
 *   `await env.STREAM.clip`
 *   `await env.STREAM.videos.*`
 *   `await env.STREAM.watermarks.*`
 *   `await env.STREAM.liveInputs.*`
 * - Per-video operations:
 *   `await env.STREAM.video(id).downloads.*`
 *   `await env.STREAM.video(id).captions.*`
 * - Per-live-input operations:
 *   `await env.STREAM.liveInput(id).outputs.*`
 *   `await env.STREAM.liveInput(id).videos.*`
 *
 * Example usage:
 * ```ts
 * await env.STREAM.video(id).downloads.generate();
 *
 * const video = env.STREAM.video(id);
 * const captions = await video.captions.list();
 * const videoDetails = await video.details();
 * ```
 */
interface StreamBinding {
  /**
   * Returns a handle scoped to a single video for per-video operations.
   * @param id The unique identifier for the video.
   * @returns A handle for per-video operations.
   */
  video(id: string): StreamVideoHandle;
  /**
   * Uploads a new video from a provided URL.
   * @param url The URL to upload from.
   * @param params Optional upload parameters.
   * @returns The uploaded video details.
   * @throws {BadRequestError} if the upload parameter is invalid or the URL is invalid
   * @throws {QuotaReachedError} if the account storage capacity is exceeded
   * @throws {MaxFileSizeError} if the file size is too large
   * @throws {RateLimitedError} if the server received too many requests
   * @throws {AlreadyUploadedError} if a video was already uploaded to this URL
   * @throws {InternalError} if an unexpected error occurs
   */
  upload(url: string, params?: StreamUrlUploadParams): Promise<StreamVideo>;
  /**
   * Creates a direct upload that allows video uploads without an API key.
   * @param params Parameters for the direct upload
   * @returns The direct upload details.
   * @throws {BadRequestError} if the parameters are invalid
   * @throws {RateLimitedError} if the server received too many requests
   * @throws {InternalError} if an unexpected error occurs
   */
  createDirectUpload(
    params: StreamDirectUploadCreateParams
  ): Promise<StreamDirectUpload>;
  /**
   * Creates a new video by clipping a time range from an existing video.
   * @param videoId The unique identifier of the source video to clip from.
   * @param params The time range to clip from the source video.
   * @returns The details of the newly created clip.
   * @throws {NotFoundError} if the source video is not found
   * @throws {BadRequestError} if the time range is invalid or extends past the end of the source video
   * @throws {BadRequestError} if the source video is a live stream recording
   * @throws {QuotaReachedError} if the account storage capacity is exceeded
   * @throws {RateLimitedError} if the account has too many videos processing at once
   * @throws {InternalError} if an unexpected error occurs
   */
  clip(videoId: string, params: StreamClipParams): Promise<StreamVideo>;
  /**
   * Returns a handle scoped to a single live input for per-input operations.
   * @param id The unique identifier for the live input.
   * @returns A handle for per-input operations.
   */
  liveInput(id: string): StreamLiveInputHandle;

  videos: StreamVideos;
  watermarks: StreamWatermarks;
  liveInputs: StreamLiveInputs;
}

/**
 * Handle for operations scoped to a single Stream video.
 */
interface StreamVideoHandle {
  /**
   * The unique identifier for the video.
   */
  id: string;
  /**
   * Get a full videos details
   * @returns The full video details.
   * @throws {NotFoundError} if the video is not found
   * @throws {InternalError} if an unexpected error occurs
   */
  details(): Promise<StreamVideo>;
  /**
   * Update details for a single video.
   * @param params The fields to update for the video.
   * @returns The updated video details.
   * @throws {NotFoundError} if the video is not found
   * @throws {BadRequestError} if the parameters are invalid
   * @throws {InternalError} if an unexpected error occurs
   */
  update(params: StreamUpdateVideoParams): Promise<StreamVideo>;
  /**
   * Deletes a video and its copies from Cloudflare Stream.
   * @returns A promise that resolves when deletion completes.
   * @throws {NotFoundError} if the video is not found
   * @throws {InternalError} if an unexpected error occurs
   */
  delete(): Promise<void>;
  /**
   * Creates a signed URL token for a video.
   * @param options Optional settings for the token.
   * @returns The signed token that was created.
   * @throws {NotFoundError} if the video is not found
   * @throws {BadRequestError} if the options are invalid, e.g. `expiresAt` is in the past or more than 24 hours away, `notBefore` is not before `expiresAt`, or the signing key is not found or does not belong to the account
   * @throws {InternalError} if the signing key cannot be retrieved or the token cannot be signed
   */
  generateToken(options?: StreamSignedTokenOptions): Promise<string>;

  downloads: StreamScopedDownloads;
  captions: StreamScopedCaptions;
}

interface StreamVideo {
  /**
   * The unique identifier for the video.
   */
  id: string;
  /**
   * A user-defined identifier for the media creator.
   */
  creator: string | null;
  /**
   * The thumbnail URL for the video.
   */
  thumbnail: string;
  /**
   * The thumbnail timestamp percentage.
   */
  thumbnailTimestampPct: number;
  /**
   * Indicates whether the video is ready to stream.
   */
  readyToStream: boolean;
  /**
   * The date and time the video became ready to stream.
   */
  readyToStreamAt: string | null;
  /**
   * Processing status information.
   */
  status: StreamVideoStatus;
  /**
   * A user modifiable key-value store.
   */
  meta: Record<string, string>;
  /**
   * The date and time the video was created.
   */
  created: string;
  /**
   * The date and time the video was last modified.
   */
  modified: string;
  /**
   * The date and time at which the video will be deleted.
   */
  scheduledDeletion: string | null;
  /**
   * The size of the video in bytes.
   */
  size: number;
  /**
   * The preview URL for the video.
   */
  preview?: string;
  /**
   * Origins allowed to display the video.
   */
  allowedOrigins: Array<string>;
  /**
   * Indicates whether signed URLs are required.
   */
  requireSignedURLs: boolean | null;
  /**
   * The date and time the video was uploaded.
   */
  uploaded: string | null;
  /**
   * The date and time when the upload URL expires.
   */
  uploadExpiry: string | null;
  /**
   * The maximum size in bytes for direct uploads.
   */
  maxSizeBytes: number | null;
  /**
   * The maximum duration in seconds for direct uploads.
   */
  maxDurationSeconds: number | null;
  /**
   * The video duration in seconds. -1 indicates unknown.
   */
  duration: number;
  /**
   * Input metadata for the original upload.
   */
  input: StreamVideoInput;
  /**
   * Playback URLs for the video.
   */
  hlsPlaybackUrl: string;
  dashPlaybackUrl: string;
  /**
   * The watermark applied to the video, if any.
   */
  watermark: StreamWatermark | null;
  /**
   * The live input id associated with the video, if any.
   */
  liveInputId?: string | null;
  /**
   * The source video id if this is a clip.
   */
  clippedFromId: string | null;
  /**
   * Public details associated with the video.
   */
  publicDetails: StreamPublicDetails | null;
  /**
   * The unique customer code associated with the video.
   *
   * Use this to construct URLs that require a customer code, such as player URLs using signed tokens.
   * `https://customer-{customerCode}.cloudflarestream.com/{token}/iframe`
   */
  customerCode: string;
}

type StreamVideoStatus = {
  /**
   * The current processing state.
   */
  state: string;
  /**
   * The current processing step.
   */
  step?: string;
  /**
   * The percent complete as a string.
   */
  pctComplete?: string;
  /**
   * An error reason code, if applicable.
   */
  errorReasonCode: string;
  /**
   * An error reason text, if applicable.
   */
  errorReasonText: string;
};

type StreamVideoInput = {
  /**
   * The input width in pixels.
   */
  width: number;
  /**
   * The input height in pixels.
   */
  height: number;
};

type StreamPublicDetails = {
  /**
   * The public title for the video.
   */
  title: string | null;
  /**
   * The public share link.
   */
  share_link: string | null;
  /**
   * The public channel link.
   */
  channel_link: string | null;
  /**
   * The public logo URL.
   */
  logo: string | null;
};

type StreamDirectUpload = {
  /**
   * The URL an unauthenticated upload can use for a single multipart request.
   */
  uploadURL: string;
  /**
   * A Cloudflare-generated unique identifier for a media item.
   */
  id: string;
  /**
   * The watermark profile applied to the upload.
   */
  watermark: StreamWatermark | null;
  /**
   * The scheduled deletion time, if any.
   */
  scheduledDeletion: string | null;
};

type StreamDirectUploadCreateParams = {
  /**
   * The maximum duration in seconds for a video upload.
   */
  maxDurationSeconds: number;
  /**
   * The date and time after upload when videos will not be accepted.
   */
  expiry?: string;
  /**
   * A user-defined identifier for the media creator.
   */
  creator?: string;
  /**
   * A user modifiable key-value store used to reference other systems of record for
   * managing videos.
   */
  meta?: Record<string, string>;
  /**
   * Lists the origins allowed to display the video.
   */
  allowedOrigins?: Array<string>;
  /**
   * Indicates whether the video can be accessed using the id. When set to `true`,
   * a signed token must be generated with a signing key to view the video.
   */
  requireSignedURLs?: boolean;
  /**
   * The thumbnail timestamp percentage.
   */
  thumbnailTimestampPct?: number;
  /**
   * The date and time at which the video will be deleted. Include `null` to remove
   * a scheduled deletion.
   */
  scheduledDeletion?: string | null;
  /**
   * The watermark profile to apply.
   */
  watermark?: StreamDirectUploadWatermark;
};

type StreamDirectUploadWatermark = {
  /**
   * The unique identifier for the watermark profile.
   */
  id: string;
};

type StreamUrlUploadParams = {
  /**
   * Lists the origins allowed to display the video. Enter allowed origin
   * domains in an array and use `*` for wildcard subdomains. Empty arrays allow the
   * video to be viewed on any origin.
   */
  allowedOrigins?: Array<string>;
  /**
   * A user-defined identifier for the media creator.
   */
  creator?: string;
  /**
   * A user modifiable key-value store used to reference other systems of
   * record for managing videos.
   */
  meta?: Record<string, string>;
  /**
   * Indicates whether the video can be a accessed using the id. When
   * set to `true`, a signed token must be generated with a signing key to view the
   * video.
   */
  requireSignedURLs?: boolean;
  /**
   * Indicates the date and time at which the video will be deleted. Omit
   * the field to indicate no change, or include with a `null` value to remove an
   * existing scheduled deletion. If specified, must be at least 30 days from upload
   * time.
   */
  scheduledDeletion?: string | null;
  /**
   * The timestamp for a thumbnail image calculated as a percentage value
   * of the video's duration. To convert from a second-wise timestamp to a
   * percentage, divide the desired timestamp by the total duration of the video. If
   * this value is not set, the default thumbnail image is taken from 0s of the
   * video.
   */
  thumbnailTimestampPct?: number;
  /**
   * The identifier for the watermark profile
   */
  watermarkId?: string;
};

type StreamClipParams = {
  /**
   * The point in the source video, in whole seconds, where the clip starts.
   */
  startTimeSeconds: number;
  /**
   * The point in the source video, in whole seconds, where the clip ends.
   * Must be greater than `startTimeSeconds` and no later than the end of the
   * source video.
   */
  endTimeSeconds: number;
};

type StreamSignedTokenOptions = {
  /**
   * The signing key to sign the token with. When omitted, the token is signed
   * with a key Stream manages for the account.
   */
  signingKey?: StreamSigningKey;
  /**
   * When the token stops being accepted, as a `Date` or a Unix timestamp in
   * seconds. Must be in the future and no more than 24 hours from now.
   * Defaults to one hour from now.
   */
  expiresAt?: Date | number;
  /**
   * When the token starts being accepted, as a `Date` or a Unix timestamp in
   * seconds. Must be earlier than `expiresAt`. Defaults to one hour ago.
   */
  notBefore?: Date | number;
  /**
   * Whether the token can also be used to access the video's MP4 downloads.
   * @default false
   */
  downloadable?: boolean;
  /**
   * Rules that allow or block viewers by IP address or country. Rules are
   * evaluated in order, and the first rule that matches is applied.
   */
  accessRules?: StreamAccessRule[];
  /**
   * Additional flags for the token.
   */
  flags?: StreamSignedTokenFlags;
};

type StreamSigningKey = {
  /**
   * The ID of a Stream signing key.
   */
  id: string;
  /**
   * The base64-encoded private key, in PEM format, for the signing key.
   */
  pem: string;
};

type StreamSignedTokenFlags = {
  /**
   * Whether the token serves the original video without transformations.
   * @default false
   */
  original?: boolean;
};

type StreamAccessRuleAction = 'allow' | 'block';

type StreamAccessRule =
  | {
      /**
       * Matches every request. Use as the last rule to set a default action.
       */
      type: 'any';
      action: StreamAccessRuleAction;
    }
  | {
      /**
       * Matches requests from the listed IP addresses or CIDR ranges.
       */
      type: 'ip.src';
      action: StreamAccessRuleAction;
      /**
       * IPv4 or IPv6 addresses or CIDR ranges.
       */
      ip: string[];
    }
  | {
      /**
       * Matches requests from the listed countries.
       */
      type: 'ip.geoip.country';
      action: StreamAccessRuleAction;
      /**
       * Two-letter ISO 3166-1 alpha-2 country codes.
       */
      country: string[];
    };

interface StreamScopedCaptions {
  /**
   * Uploads the caption or subtitle file to the endpoint for a specific BCP47 language.
   * One caption or subtitle file per language is allowed.
   * @param language The BCP 47 language tag for the caption or subtitle.
   * @param input The caption or subtitle stream to upload.
   * @returns The created caption entry.
   * @throws {NotFoundError} if the video is not found
   * @throws {BadRequestError} if the language or file is invalid
   * @throws {InternalError} if an unexpected error occurs
   */
  upload(language: string, input: ReadableStream): Promise<StreamCaption>;
  /**
   * Generate captions or subtitles for the provided language via AI.
   * @param language The BCP 47 language tag to generate.
   * @returns The generated caption entry.
   * @throws {NotFoundError} if the video is not found
   * @throws {BadRequestError} if the language is invalid
   * @throws {StreamError} if a generated caption already exists
   * @throws {StreamError} if the video duration is too long
   * @throws {StreamError} if the video is missing audio
   * @throws {StreamError} if the requested language is not supported
   * @throws {InternalError} if an unexpected error occurs
   */
  generate(language: string): Promise<StreamCaption>;
  /**
   * Lists the captions or subtitles.
   * Use the language parameter to filter by a specific language.
   * @param language The optional BCP 47 language tag to filter by.
   * @returns The list of captions or subtitles.
   * @throws {NotFoundError} if the video or caption is not found
   * @throws {InternalError} if an unexpected error occurs
   */
  list(language?: string): Promise<StreamCaption[]>;
  /**
   * Gets the WebVTT file for a caption or subtitle track.
   * @param language The BCP 47 language tag of the track.
   * @returns The track's WebVTT file as a stream.
   * @throws {NotFoundError} if the video is not found, it has no caption for this language, or a generated caption has not finished
   * @throws {BadRequestError} if the language is not a valid BCP 47 tag
   * @throws {InternalError} if an unexpected error occurs
   */
  get(language: string): Promise<ReadableStream>;
  /**
   * Removes the captions or subtitles from a video.
   * @param language The BCP 47 language tag to remove.
   * @returns A promise that resolves when deletion completes.
   * @throws {NotFoundError} if the video or caption is not found
   * @throws {InternalError} if an unexpected error occurs
   */
  delete(language: string): Promise<void>;
}

interface StreamScopedDownloads {
  /**
   * Generates a download for a video when a video is ready to view. Available
   * types are `default` and `audio`. Defaults to `default` when omitted.
   * @param downloadType The download type to create.
   * @returns The current downloads for the video.
   * @throws {NotFoundError} if the video is not found
   * @throws {BadRequestError} if the download type is invalid
   * @throws {StreamError} if the video duration is too long to generate a download
   * @throws {StreamError} if the video is not ready to stream
   * @throws {InternalError} if an unexpected error occurs
   */
  generate(
    downloadType?: StreamDownloadType
  ): Promise<StreamDownloadGetResponse>;
  /**
   * Lists the downloads created for a video.
   * @returns The current downloads for the video.
   * @throws {NotFoundError} if the video or downloads are not found
   * @throws {InternalError} if an unexpected error occurs
   */
  get(): Promise<StreamDownloadGetResponse>;
  /**
   * Delete the downloads for a video. Available types are `default` and `audio`.
   * Defaults to `default` when omitted.
   * @param downloadType The download type to delete.
   * @returns A promise that resolves when deletion completes.
   * @throws {NotFoundError} if the video or downloads are not found
   * @throws {InternalError} if an unexpected error occurs
   */
  delete(downloadType?: StreamDownloadType): Promise<void>;
}

interface StreamVideos {
  /**
   * Lists all videos in a users account.
   * @returns The list of videos.
   * @throws {BadRequestError} if the parameters are invalid
   * @throws {InternalError} if an unexpected error occurs
   */
  list(params?: StreamVideosListParams): Promise<StreamVideo[]>;
}

interface StreamWatermarks {
  /**
   * Generate a new watermark profile
   * @param input The image stream to upload
   * @param params The watermark creation parameters.
   * @returns The created watermark profile.
   * @throws {BadRequestError} if the parameters are invalid
   * @throws {InvalidURLError} if the URL is invalid
   * @throws {TooManyWatermarksError} if the number of allowed watermarks is reached
   * @throws {InternalError} if an unexpected error occurs
   */
  generate(
    input: ReadableStream,
    params: StreamWatermarkCreateParams
  ): Promise<StreamWatermark>;
  /**
   * Generate a new watermark profile
   * @param url The image url to upload
   * @param params The watermark creation parameters.
   * @returns The created watermark profile.
   * @throws {BadRequestError} if the parameters are invalid
   * @throws {InvalidURLError} if the URL is invalid
   * @throws {TooManyWatermarksError} if the number of allowed watermarks is reached
   * @throws {InternalError} if an unexpected error occurs
   */
  generate(
    url: string,
    params: StreamWatermarkCreateParams
  ): Promise<StreamWatermark>;
  /**
   * Lists all watermark profiles for an account.
   * @returns The list of watermark profiles.
   * @throws {InternalError} if an unexpected error occurs
   */
  list(): Promise<StreamWatermark[]>;
  /**
   * Retrieves details for a single watermark profile.
   * @param watermarkId The watermark profile identifier.
   * @returns The watermark profile details.
   * @throws {NotFoundError} if the watermark is not found
   * @throws {InternalError} if an unexpected error occurs
   */
  get(watermarkId: string): Promise<StreamWatermark>;
  /**
   * Deletes a watermark profile.
   * @param watermarkId The watermark profile identifier.
   * @returns A promise that resolves when deletion completes.
   * @throws {NotFoundError} if the watermark is not found
   * @throws {InternalError} if an unexpected error occurs
   */
  delete(watermarkId: string): Promise<void>;
}

type StreamUpdateVideoParams = {
  /**
   * Lists the origins allowed to display the video. Enter allowed origin
   * domains in an array and use `*` for wildcard subdomains. Empty arrays allow the
   * video to be viewed on any origin.
   */
  allowedOrigins?: Array<string>;
  /**
   * A user-defined identifier for the media creator.
   */
  creator?: string;
  /**
   * The maximum duration in seconds for a video upload. Can be set for a
   * video that is not yet uploaded to limit its duration. Uploads that exceed the
   * specified duration will fail during processing. A value of `-1` means the value
   * is unknown.
   */
  maxDurationSeconds?: number;
  /**
   * A user modifiable key-value store used to reference other systems of
   * record for managing videos.
   */
  meta?: Record<string, string>;
  /**
   * Indicates whether the video can be a accessed using the id. When
   * set to `true`, a signed token must be generated with a signing key to view the
   * video.
   */
  requireSignedURLs?: boolean;
  /**
   * Indicates the date and time at which the video will be deleted. Omit
   * the field to indicate no change, or include with a `null` value to remove an
   * existing scheduled deletion. If specified, must be at least 30 days from upload
   * time.
   */
  scheduledDeletion?: string | null;
  /**
   * The timestamp for a thumbnail image calculated as a percentage value
   * of the video's duration. To convert from a second-wise timestamp to a
   * percentage, divide the desired timestamp by the total duration of the video. If
   * this value is not set, the default thumbnail image is taken from 0s of the
   * video.
   */
  thumbnailTimestampPct?: number;
};

type StreamCaption = {
  /**
   * Whether the caption was generated via AI.
   */
  generated?: boolean;
  /**
   * The language label displayed in the native language to users.
   */
  label: string;
  /**
   * The language tag in BCP 47 format.
   */
  language: string;
  /**
   * The status of a generated caption.
   */
  status?: 'ready' | 'inprogress' | 'error';
};

type StreamDownloadStatus = 'ready' | 'inprogress' | 'error';

type StreamDownloadType = 'default' | 'audio';

type StreamDownload = {
  /**
   * Indicates the progress as a percentage between 0 and 100.
   */
  percentComplete: number;
  /**
   * The status of a generated download.
   */
  status: StreamDownloadStatus;
  /**
   * The URL to access the generated download.
   */
  url?: string;
};

/**
 * An object with download type keys. Each key is optional and only present if that
 * download type has been created.
 */
type StreamDownloadGetResponse = {
  /**
   * The audio-only download. Only present if this download type has been created.
   */
  audio?: StreamDownload;
  /**
   * The default video download. Only present if this download type has been created.
   */
  default?: StreamDownload;
};

type StreamWatermarkPosition =
  | 'upperRight'
  | 'upperLeft'
  | 'lowerLeft'
  | 'lowerRight'
  | 'center';

type StreamWatermark = {
  /**
   * The unique identifier for a watermark profile.
   */
  id: string;
  /**
   * The size of the image in bytes.
   */
  size: number;
  /**
   * The height of the image in pixels.
   */
  height: number;
  /**
   * The width of the image in pixels.
   */
  width: number;
  /**
   * The date and a time a watermark profile was created.
   */
  created: string;
  /**
   * The source URL for a downloaded image. If the watermark profile was created via
   * direct upload, this field is null.
   */
  downloadedFrom: string | null;
  /**
   * A short description of the watermark profile.
   */
  name: string;
  /**
   * The translucency of the image. A value of `0.0` makes the image completely
   * transparent, and `1.0` makes the image completely opaque. Note that if the image
   * is already semi-transparent, setting this to `1.0` will not make the image
   * completely opaque.
   */
  opacity: number;
  /**
   * The whitespace between the adjacent edges (determined by position) of the video
   * and the image. `0.0` indicates no padding, and `1.0` indicates a fully padded
   * video width or length, as determined by the algorithm.
   */
  padding: number;
  /**
   * The size of the image relative to the overall size of the video. This parameter
   * will adapt to horizontal and vertical videos automatically. `0.0` indicates no
   * scaling (use the size of the image as-is), and `1.0 `fills the entire video.
   */
  scale: number;
  /**
   * The location of the image. Valid positions are: `upperRight`, `upperLeft`,
   * `lowerLeft`, `lowerRight`, and `center`. Note that `center` ignores the
   * `padding` parameter.
   */
  position: StreamWatermarkPosition;
};

type StreamWatermarkCreateParams = {
  /**
   * A short description of the watermark profile.
   */
  name?: string;
  /**
   * The translucency of the image. A value of `0.0` makes the image completely
   * transparent, and `1.0` makes the image completely opaque. Note that if the
   * image is already semi-transparent, setting this to `1.0` will not make the
   * image completely opaque.
   */
  opacity?: number;
  /**
   * The whitespace between the adjacent edges (determined by position) of the
   * video and the image. `0.0` indicates no padding, and `1.0` indicates a fully
   * padded video width or length, as determined by the algorithm.
   */
  padding?: number;
  /**
   * The size of the image relative to the overall size of the video. This
   * parameter will adapt to horizontal and vertical videos automatically. `0.0`
   * indicates no scaling (use the size of the image as-is), and `1.0 `fills the
   * entire video.
   */
  scale?: number;
  /**
   * The location of the image.
   */
  position?: StreamWatermarkPosition;
};

type StreamVideosListParams = {
  /**
   * The maximum number of videos to return.
   */
  limit?: number;
  /**
   * Return videos created before this timestamp.
   * (RFC3339/RFC3339Nano)
   */
  before?: string;
  /**
   * Comparison operator for the `before` field.
   * @default 'lt'
   */
  beforeComp?: StreamPaginationComparison;
  /**
   * Return videos created after this timestamp.
   * (RFC3339/RFC3339Nano)
   */
  after?: string;
  /**
   * Comparison operator for the `after` field.
   * @default 'gte'
   */
  afterComp?: StreamPaginationComparison;
};

type StreamPaginationComparison = 'eq' | 'gt' | 'gte' | 'lt' | 'lte';

interface StreamLiveInputs {
  /**
   * Creates a live input.
   * @param params Optional settings for the live input.
   * @returns The created live input, including its ingest credentials.
   * @throws {BadRequestError} if the parameters are invalid
   * @throws {TooManyLiveInputsError} if the account's live input limit is reached
   * @throws {StreamError} if reusing a non-expired `idempotencyKey` whose live input was deleted (HTTP 409, code `10077`)
   * @throws {InternalError} if an unexpected error occurs
   */
  create(params?: StreamLiveInputCreateParams): Promise<StreamLiveInput>;
  /**
   * Lists the live inputs in the account, newest first by default.
   * @param params Pagination parameters with `includeCounts: true`.
   * @returns The page of live input summaries along with `range` and `total` counts.
   * @throws {BadRequestError} if the parameters are invalid
   * @throws {InternalError} if an unexpected error occurs
   */
  list(
    params: StreamLiveInputsListParams & { includeCounts: true }
  ): Promise<StreamLiveInputsListWithCountsResponse>;
  /**
   * Lists the live inputs in the account, newest first by default.
   * @param params Optional pagination parameters.
   * @returns The list of live input summaries.
   * @throws {BadRequestError} if the parameters are invalid
   * @throws {InternalError} if an unexpected error occurs
   */
  list(
    params?: StreamLiveInputsListParams & { includeCounts?: false }
  ): Promise<StreamLiveInputSummary[]>;
  /**
   * Lists the live inputs in the account, newest first by default.
   * @param params Optional pagination parameters.
   * @returns The list of live input summaries, or an object with `liveInputs`, `range`, and `total` when `includeCounts` is `true`.
   * @throws {BadRequestError} if the parameters are invalid
   * @throws {InternalError} if an unexpected error occurs
   */
  list(
    params?: StreamLiveInputsListParams
  ): Promise<StreamLiveInputSummary[] | StreamLiveInputsListWithCountsResponse>;
}

/**
 * Handle for operations scoped to a single Stream live input.
 */
interface StreamLiveInputHandle {
  /**
   * The unique identifier for the live input.
   */
  id: string;
  /**
   * Gets a live input's full details, including ingest credentials and
   * connection status.
   * @returns The live input details.
   * @throws {NotFoundError} if the live input is not found
   * @throws {BadRequestError} if the live input ID is invalid
   * @throws {InternalError} if an unexpected error occurs
   */
  details(): Promise<StreamLiveInput>;
  /**
   * Updates a live input.
   * @param params The fields to update.
   * @returns The updated live input details.
   * @throws {NotFoundError} if the live input is not found
   * @throws {BadRequestError} if the parameters are invalid
   * @throws {ForbiddenError} if enabling a live input that Cloudflare disabled
   * @throws {InternalError} if an unexpected error occurs
   */
  update(params: StreamLiveInputUpdateParams): Promise<StreamLiveInput>;
  /**
   * Deletes a live input. Videos recorded from it are not deleted.
   * @returns A promise that resolves when deletion completes.
   * @throws {NotFoundError} if the live input is not found
   * @throws {BadRequestError} if the live input ID is invalid
   * @throws {InternalError} if an unexpected error occurs
   */
  delete(): Promise<void>;
  /**
   * Replaces the live input's RTMPS stream keys, SRT passphrases and WebRTC
   * publish URL. New connections with old credentials fail immediately, and
   * active broadcasts using stale credentials are disconnected shortly after
   * rotation.
   * @returns The live input details with the new credentials.
   * @throws {NotFoundError} if the live input is not found
   * @throws {BadRequestError} if the live input ID is invalid
   * @throws {InternalError} if an unexpected error occurs
   */
  rotateKeys(): Promise<StreamLiveInput>;

  outputs: StreamLiveInputOutputs;
  videos: StreamLiveInputVideos;
}

interface StreamLiveInput {
  /**
   * The unique identifier for the live input.
   */
  id: string;
  /**
   * The date and time the live input was created.
   */
  created: string;
  /**
   * The date and time the live input was last modified.
   */
  modified: string;
  /**
   * Indicates whether the live input accepts connections. Disabling a live
   * input rejects new broadcasts and terminates active broadcasts.
   */
  enabled: boolean;
  /**
   * The date and time the ingest credentials were last rotated, or `null` if
   * they have never been rotated.
   */
  keysRotatedAt: string | null;
  /**
   * A user modifiable key-value store used to reference other systems of
   * record for managing live inputs.
   */
  meta: Record<string, string>;
  /**
   * The creator assigned to videos recorded from this live input.
   */
  defaultCreator: string | null;
  /**
   * The number of days after which recordings are deleted, calculated from
   * when a recording finishes, or `null` if they are kept indefinitely.
   */
  deleteRecordingAfterDays: number | null;
  /**
   * Indicates whether playback prefers low-latency HLS when the broadcast
   * supports it.
   */
  preferLowLatency: boolean;
  /**
   * Settings for recording broadcasts to this live input.
   */
  recording: StreamLiveInputRecordingSettings;
  /**
   * Details for broadcasting to this live input over RTMPS.
   */
  rtmps: StreamLiveInputRtmpEndpoint;
  /**
   * Details for playing back the broadcast over RTMPS, if enabled.
   */
  rtmpsPlayback: StreamLiveInputRtmpEndpoint | null;
  /**
   * Details for broadcasting to this live input over SRT, if enabled.
   */
  srt: StreamLiveInputSrtEndpoint | null;
  /**
   * Details for playing back the broadcast over SRT, if enabled.
   */
  srtPlayback: StreamLiveInputSrtEndpoint | null;
  /**
   * The URL for broadcasting to this live input over WebRTC (WHIP), if enabled.
   */
  webRTCPublishUrl: string | null;
  /**
   * The URL for playing back the broadcast over WebRTC (WHEP), if enabled.
   */
  webRTCPlaybackUrl: string | null;
  /**
   * The HLS manifest URL for playing back the live input.
   */
  hlsPlaybackUrl: string;
  /**
   * The DASH manifest URL for playing back the live input.
   */
  dashPlaybackUrl: string;
  /**
   * The connection status of the live input, or `null` if it has never
   * connected.
   */
  status: StreamLiveInputStatus | null;
}

/**
 * The summary of a live input returned when listing live inputs.
 */
type StreamLiveInputSummary = Pick<
  StreamLiveInput,
  | 'id'
  | 'created'
  | 'modified'
  | 'enabled'
  | 'meta'
  | 'deleteRecordingAfterDays'
>;

type StreamLiveInputRtmpEndpoint = {
  /**
   * The RTMPS URL to connect to.
   */
  url: string;
  /**
   * The stream key to use with the URL.
   */
  streamKey: string;
};

type StreamLiveInputSrtEndpoint = {
  /**
   * The SRT URL to connect to.
   */
  url: string;
  /**
   * The SRT stream ID to use with the URL.
   */
  streamId: string;
  /**
   * The SRT passphrase to use with the URL.
   */
  passphrase: string;
};

type StreamLiveInputRecordingMode = 'automatic' | 'off';

type StreamLiveInputRecordingSettings = {
  /**
   * Whether broadcasts are recorded. With `automatic`, each broadcast is
   * recorded as a video once it starts.
   */
  mode: StreamLiveInputRecordingMode;
  /**
   * The number of seconds to wait for a broadcast to reconnect before the
   * recording ends. Must be an integer between `0` and `86400` (24 hours),
   * where `0` uses the default. Forced to `0` when `preferLowLatency` is
   * `true`.
   */
  timeoutSeconds: number;
  /**
   * Indicates whether recordings, and the live broadcast when played back by
   * live input ID, require signed URLs.
   */
  requireSignedURLs: boolean;
  /**
   * The origins allowed to display recordings and the live broadcast. Empty
   * arrays allow any origin.
   */
  allowedOrigins: string[];
  /**
   * Indicates whether the live viewer count is hidden.
   */
  hideLiveViewerCount: boolean;
};

/**
 * Recording settings to apply to a live input. These replace the existing
 * recording settings: omitted fields are reset to their defaults.
 */
type StreamLiveInputRecordingParams = {
  /**
   * Whether broadcasts are recorded.
   */
  mode: StreamLiveInputRecordingMode;
  /**
   * The number of seconds to wait for a broadcast to reconnect before the
   * recording ends. Must be an integer between `0` and `86400` (24 hours),
   * where `0` uses the default. Forced to `0` when `preferLowLatency` is
   * `true`.
   * @default 0
   */
  timeoutSeconds?: number;
  /**
   * Indicates whether recordings, and the live broadcast when played back by
   * live input ID, require signed URLs.
   * @default false
   */
  requireSignedURLs?: boolean;
  /**
   * The origins allowed to display recordings and the live broadcast. At most
   * 50 origins, each at most 128 characters, with no protocol, path, or query
   * string and at most one `*` wildcard per origin. Empty arrays allow any
   * origin.
   * @default []
   */
  allowedOrigins?: string[];
  /**
   * Indicates whether the live viewer count is hidden.
   * @default false
   */
  hideLiveViewerCount?: boolean;
};

type StreamLiveInputCreateParams = {
  /**
   * Optional metadata for a live input.
   */
  meta?: Record<string, string>;
  /**
   * The creator assigned to videos recorded from this live input.
   */
  defaultCreator?: string;
  /**
   * Settings for recording broadcasts to this live input.
   */
  recording?: StreamLiveInputRecordingParams;
  /**
   * The number of days after which recordings are deleted, calculated from
   * when a recording finishes. Must be an integer between `30` and `1096`.
   */
  deleteRecordingAfterDays?: number;
  /**
   * Indicates whether playback prefers low-latency HLS when the broadcast
   * supports it.
   * @default false
   */
  preferLowLatency?: boolean;
  /**
   * Indicates whether the live input accepts connections.
   * @default true
   */
  enabled?: boolean;
  /**
   * An account-scoped unique key that makes creation idempotent. Retrying a
   * create with the same key returns the live input the first request created.
   * Must be Latin-1 without control characters and at most 255 bytes; an empty
   * string is ignored. Keys expire after 6 hours. Reusing a non-expired key
   * whose live input was deleted fails with HTTP 409 (`code: 10077`).
   */
  idempotencyKey?: string;
};

type StreamLiveInputUpdateParams = {
  /**
   * Optional metadata for a live input.
   */
  meta?: Record<string, string>;
  /**
   * The creator assigned to videos recorded from this live input. 
   */
  defaultCreator?: string | null;
  /**
   * Settings for recording broadcasts to this live input.
   */
  recording?: StreamLiveInputRecordingParams;
  /**
   * The number of days after which recordings are deleted, calculated from
   * when a recording finishes. Must be an integer between `30` and `1096`.
   * Changes only affect future recordings. Include `null` to keep recordings
   * indefinitely.
   */
  deleteRecordingAfterDays?: number | null;
  /**
   * Indicates whether playback prefers low-latency HLS when the broadcast
   * supports it.
   */
  preferLowLatency?: boolean;
  /**
   * Indicates whether the live input accepts connections. Setting this to
   * `false` rejects new broadcasts and terminates active broadcasts.
   */
  enabled?: boolean;
};

type StreamLiveInputsListParams = {
  /**
   * The maximum number of live inputs to return, up to `1000` (values above
   * `1000` are clamped to `1000`). Defaults to `1000` when any pagination
   * parameter (`asc`, `before`, `after`) is provided, or no limit otherwise.
   */
  limit?: number;
  /**
   * Lists live inputs in ascending order of creation when `true`.
   * @default false
   */
  asc?: boolean;
  /**
   * Return live inputs created before this timestamp.
   * (RFC3339/RFC3339Nano)
   */
  before?: string;
  /**
   * Return live inputs created after this timestamp.
   * (RFC3339/RFC3339Nano)
   */
  after?: string;
  /**
   * Include the `range` and `total` live input counts in the response.
   * @default false
   */
  includeCounts?: boolean;
};

type StreamLiveInputsListWithCountsResponse = {
  /**
   * The list of live input summaries for the requested page.
   */
  liveInputs: StreamLiveInputSummary[];
  /**
   * The total number of live inputs matching the requested time range,
   * before `limit` is applied.
   */
  range: number;
  /**
   * The total number of live inputs in the account.
   */
  total: number;
};

type StreamLiveInputState = 'connected' | 'connecting' | 'disconnected';

type StreamLiveInputStateReason =
  | 'connected'
  | 'reconnected'
  | 'failed_to_connect'
  | 'failed_to_reconnect'
  | 'client_disconnect'
  | 'ttl_exceeded'
  | 'reconnecting'
  | 'new_configuration_accepted';

type StreamLiveInputIngestProtocol = 'rtmp' | 'srt' | 'webrtc' | 'rtp' | '';

type StreamLiveInputStatusEntry = {
  /**
   * The connection state.
   */
  state: StreamLiveInputState;
  /**
   * Why the state was entered, if known.
   */
  reason?: StreamLiveInputStateReason;
  /**
   * The date and time the state was entered.
   */
  statusEnteredAt: string;
  /**
   * The protocol of the connection, or an empty string if unknown.
   */
  ingestProtocol: StreamLiveInputIngestProtocol;
};

type StreamLiveInputStatus = {
  /**
   * The current connection state.
   */
  current: StreamLiveInputStatusEntry & {
    /**
     * The date and time the current state was last confirmed.
     */
    statusLastSeen: string;
  };
  /**
   * Previous connection states, oldest first.
   */
  history: StreamLiveInputStatusEntry[];
};

interface StreamLiveInputOutputs {
  /**
   * Lists the outputs the live input forwards broadcasts to.
   * @returns The list of outputs.
   * @throws {NotFoundError} if the live input is not found
   * @throws {BadRequestError} if the live input ID is invalid
   * @throws {InternalError} if an unexpected error occurs
   */
  list(): Promise<StreamLiveInputOutput[]>;
  /**
   * Creates an output that forwards broadcasts to another RTMP(S) or SRT
   * destination.
   * @param params The output to create.
   * @returns The created output.
   * @throws {NotFoundError} if the live input is not found
   * @throws {BadRequestError} if the parameters are invalid
   * @throws {InvalidURLError} if the URL is invalid or not allowed
   * @throws {TooManyLiveOutputsError} if the live input's output limit is reached
   * @throws {InternalError} if an unexpected error occurs
   */
  create(
    params: StreamLiveInputOutputCreateParams
  ): Promise<StreamLiveInputOutput>;
  /**
   * Updates an output.
   * @param outputId The unique identifier of the output.
   * @param params The fields to update.
   * @returns The updated output.
   * @throws {NotFoundError} if the live input or output is not found
   * @throws {BadRequestError} if the parameters are invalid
   * @throws {InternalError} if an unexpected error occurs
   */
  update(
    outputId: string,
    params: StreamLiveInputOutputUpdateParams
  ): Promise<StreamLiveInputOutput>;
  /**
   * Deletes an output.
   * @param outputId The unique identifier of the output.
   * @returns A promise that resolves when deletion completes.
   * @throws {NotFoundError} if the live input or output is not found
   * @throws {BadRequestError} if the live input ID or output ID is invalid
   * @throws {InternalError} if an unexpected error occurs
   */
  delete(outputId: string): Promise<void>;
}

type StreamLiveInputOutput = {
  /**
   * The unique identifier for the output.
   */
  id: string;
  /**
   * The RTMP(S) or SRT URL broadcasts are forwarded to.
   */
  url: string;
  /**
   * The stream key used with the URL, if any.
   */
  streamKey: string | null;
  /**
   * Indicates whether broadcasts are forwarded to the output.
   */
  enabled: boolean;
  /**
   * The connection status of the output, or `null` if it has never
   * connected.
   */
  status: StreamLiveInputStatus | null;
};

type StreamLiveInputOutputCreateParams = {
  /**
   * The RTMP(S) or SRT URL to forward broadcasts to.
   */
  url: string;
  /**
   * The stream key to use with RTMP(S) outputs. For SRT outputs, omit
   * `streamKey` and pass `streamid` and `passphrase` as query parameters in
   * `url`.
   */
  streamKey?: string;
  /**
   * Indicates whether broadcasts are forwarded to the output.
   * @default true
   */
  enabled?: boolean;
};

type StreamLiveInputOutputUpdateParams = {
  /**
   * Indicates whether broadcasts are forwarded to the output.
   */
  enabled: boolean;
};

interface StreamLiveInputVideos {
  /**
   * Lists the videos recorded from the live input.
   * @param params Optional pagination parameters.
   * @returns The list of videos.
   * @throws {BadRequestError} if the parameters are invalid
   * @throws {InternalError} if an unexpected error occurs
   */
  list(params?: StreamVideosListParams): Promise<StreamVideo[]>;
}

/**
 * Error object for Stream binding operations.
 */
interface StreamError extends Error {
  readonly code: number;
  readonly statusCode: number;
  readonly message: string;
  readonly stack?: string;
}

interface InternalError extends StreamError {
  name: 'InternalError';
}

interface BadRequestError extends StreamError {
  name: 'BadRequestError';
}

interface NotFoundError extends StreamError {
  name: 'NotFoundError';
}

interface ForbiddenError extends StreamError {
  name: 'ForbiddenError';
}

interface RateLimitedError extends StreamError {
  name: 'RateLimitedError';
}

interface QuotaReachedError extends StreamError {
  name: 'QuotaReachedError';
}

interface MaxFileSizeError extends StreamError {
  name: 'MaxFileSizeError';
}

interface InvalidURLError extends StreamError {
  name: 'InvalidURLError';
}

interface AlreadyUploadedError extends StreamError {
  name: 'AlreadyUploadedError';
}

interface TooManyWatermarksError extends StreamError {
  name: 'TooManyWatermarksError';
}

interface TooManyLiveInputsError extends StreamError {
  name: 'TooManyLiveInputsError';
}

interface TooManyLiveOutputsError extends StreamError {
  name: 'TooManyLiveOutputsError';
}
