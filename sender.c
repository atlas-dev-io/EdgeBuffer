#include <stdio.h>
#include <stdlib.h>
#include <errno.h>
#include <string.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <strings.h>
#include <unistd.h>

int
main(int argc, char *argv[])
{

  if (argc != 3) 
  {
    printf("Incorrect number of parameters\n");
    exit(1);
  }

  int sockfd = socket(AF_INET, SOCK_STREAM, 0);
  if (sockfd == -1) 
  {
    fprintf(stderr, "tcp socket error,errno:%d,%s\n", errno, strerror(errno));
		exit(1);
  }

  struct sockaddr_in dest_addr;

  dest_addr.sin_family = AF_INET;
  dest_addr.sin_addr.s_addr = inet_addr(argv[1]);
  dest_addr.sin_port = htons(atoi(argv[2]));
  

  int ret = connect(sockfd, (const struct sockaddr *) &dest_addr, sizeof(dest_addr));

  if (ret < 0)
	{
		fprintf(stderr, "connect error,errno:%d,%s\n",errno,strerror(errno));
		exit(1);
	}

	char buf[128] = {0};

  // Simulated data
  int msg_id = 0;
  

  while(1)
	{
	  //printf("Please enter:");
		//scanf("%s",buf);
    snprintf(buf, sizeof(buf), "sensor_data, id = %d\n", msg_id++);
    write(sockfd,buf, strlen(buf));
		bzero(buf,128);

    sleep(1);
	}



  return 0;
}
