import React, {useState} from 'react';
import styles from './Video.module.css';

const VIDEOS = {
  x64: {
    id: '5ws9RY33JBY',
    picture: '/images/video-x64.jpg',
    name: 'New in 0.2.0: x64 programs',
    title: 'PocketNT 0.2.0: x64 Windows programs on Android',
    caption: 'PocketNT 0.2.0 on a Pixel 10 Pro, 1:40: x64 programs, LibreOffice, and what else is new.',
  },
  first: {
    id: 'SWrLO1bKi5s',
    picture: '/images/video.jpg',
    name: 'From the download to the desktop',
    title: 'PocketNT, from the download of Windows to its desktop',
    caption: 'PocketNT 0.1.0 on a Pixel 10 Pro, 1:49: from the download of Windows to its programs.',
  },
} as const;
type Name = keyof typeof VIDEOS;

/** Shows the videos named, the first of them large and the others to choose. YouTube is asked for nothing until somebody plays one. */
export default function Video({show = ['x64', 'first']}: {show?: Name[]}) {
  const [name, setName] = useState<Name>(show[0]);
  const [plays, setPlays] = useState(false);
  const video = VIDEOS[name];
  return (
    <figure className="blog-figure">
      {plays ? (
        <iframe
          key={video.id}
          className={styles.screen}
          src={`https://www.youtube-nocookie.com/embed/${video.id}?autoplay=1&rel=0`}
          title={video.title}
          allow="autoplay; encrypted-media; fullscreen; picture-in-picture"
          referrerPolicy="strict-origin-when-cross-origin"
          allowFullScreen
        />
      ) : (
        <a
          href={`https://youtu.be/${video.id}`}
          onClick={(e) => {
            if (e.metaKey || e.ctrlKey || e.shiftKey) return;
            e.preventDefault();
            setPlays(true);
          }}>
          <img className={styles.screen} src={video.picture} width={1280} height={720} alt={`Play the video: ${video.title}`} />
        </a>
      )}
      <figcaption>{video.caption} It plays from YouTube.</figcaption>
      {show.length > 1 && (
        <div className={styles.choice} role="group" aria-label="Choose a video">
          {show.map((n) => (
            <button
              key={n}
              type="button"
              aria-pressed={n === name}
              onClick={() => {
                if (n === name) return;
                setName(n);
                setPlays(true);
              }}>
              <img src={VIDEOS[n].picture} width={1280} height={720} alt="" />
              <span>{VIDEOS[n].name}</span>
            </button>
          ))}
        </div>
      )}
    </figure>
  );
}
