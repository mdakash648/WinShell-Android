import React from 'react';
import Img from '@theme-original/MDXComponents/Img';
import type {Props} from '@theme/MDXComponents/Img';

/** A desktop is small on a phone: a tap shows the picture in its full size. */
export default function BigImg(props: Props) {
  return (
    <a href={props.src} target="_blank">
      <Img {...props} />
    </a>
  );
}
